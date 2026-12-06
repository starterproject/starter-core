/*
 * starter-core - debug-server.c
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#ifdef __linux__
#include <sys/ioctl.h>
#include <linux/sockios.h>
#endif

#include <gio/gio.h>

#ifdef G_OS_UNIX
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <starter/error.h>
#include <starter/client.h>

#include "debug-server.h"
#include "task-manager.h"

#define ST_CORE_DEBUG_OBJECT_PATH "/org/starter/core/debug"
#define ST_CORE_DEBUG_INTERFACE "org.starter.Core.Debug"

/* Drop clients whose TCP send queue stays above this (slow / stuck consumer). */
#define DEBUG_SLOW_SEND_BYTES (256 * 1024)
/* Half-close / CLOSE-WAIT reclaim; keep short so attach churn stays clean. */
#define DEBUG_WATCHDOG_INTERVAL_MS 250
/* Engine marshal timeout: never leave a GDBus reply pending forever. */
#define DEBUG_ENGINE_METHOD_TIMEOUT_MS 3000

typedef struct
{
  gchar *address;
  guint16 port;
  guint state;
} DebugPeer;

typedef struct
{
  guint handle;
  gchar *id;
} DebugPoint;

typedef struct
{
  STCore *core;			/* not owned */
  GDBusServer *server;
  GPtrArray *connections;
  GDBusNodeInfo *introspection_data;
  GHashTable *peers;		/* name -> DebugPeer */

  /*
   * Debug I/O runs on a dedicated thread so engine/MySQL work on the core
   * main loop cannot starve accept/auth/method handling (and vice versa:
   * method work that needs plant state is marshaled to engine_context).
   */
  GMainContext *listen_context;	/* debug thread context (GDBusServer) */
  GMainContext *engine_context;	/* core/main (or test) context */
  GMainLoop *loop;
  GThread *thread;
  GMutex life_mutex;
  GCond life_cond;
  gboolean thread_ready;
  gboolean thread_start_ok;
  GError *thread_start_error;
  guint watchdog_id;

  GMutex lock;			/* connections, peers, bp/wp, pause, var_last */

  gchar *bind_host;
  guint16 bind_port;
  gchar *client_address;

  GHashTable *breakpoints;	/* handle(guint) -> DebugPoint */
  GHashTable *watchpoints;	/* handle(guint) -> DebugPoint */
  GHashTable *var_last_values;	/* name -> gdouble* last VarChanged value */
  guint next_handle;
  gboolean paused;
  gchar *stop_reason;		/* "breakpoint" | "watchpoint" | NULL */
  gchar *stop_id;
  gdouble stop_value;
  guint stop_handle;

  /* Plant counts for GetStatus (written on engine, read under lock). */
  guint cached_n_inputs;
  guint cached_n_outputs;
  guint cached_n_pending;
  guint cached_n_variables;

  /* Optional debug-client auth (SHA-256 digest of token; empty = open). */
  gchar *auth_token;
  guchar *auth_digest;
  gsize auth_digest_len;
  gboolean auth_open;
} STCoreDebugPrivate;

#define DEBUG_CONN_AUTH_KEY "st-core-debug-authenticated"

static void debug_update_auth_digest (STCoreDebugPrivate * priv);
static gboolean debug_token_digest_ok (STCoreDebugPrivate * priv,
				       const gchar * token);
static gboolean debug_conn_is_authenticated (STCoreDebugPrivate * priv,
					     GDBusConnection * conn);
static void debug_conn_set_authenticated (GDBusConnection * conn,
					  gboolean ok);

struct _STCoreDebug
{
  GObject parent_instance;
};

G_DEFINE_TYPE_WITH_PRIVATE (STCoreDebug, st_core_debug, G_TYPE_OBJECT)
#define ST_CORE_DEBUG_GET_PRIVATE(obj) \
  ((STCoreDebugPrivate *) st_core_debug_get_instance_private (ST_CORE_DEBUG (obj)))
/* Generated from data/dbus/org.starter.Core.Debug.xml */
     static const gchar introspection_xml[] =
#include "debug-introspection.inc"
       ;

     static void debug_peer_free (gpointer data)
{
  DebugPeer *peer = data;

  if (peer == NULL)
    return;
  g_free (peer->address);
  g_free (peer);
}

static void
debug_point_free (gpointer data)
{
  DebugPoint *point = data;

  if (point == NULL)
    return;
  g_free (point->id);
  g_free (point);
}

static gboolean
parse_bind_spec (const gchar * spec, gchar ** host_out, guint16 * port_out,
		 GError ** error)
{
  const gchar *colon;
  gchar *host;
  unsigned long port;
  char *end = NULL;

  g_return_val_if_fail (spec != NULL, FALSE);
  g_return_val_if_fail (host_out != NULL, FALSE);
  g_return_val_if_fail (port_out != NULL, FALSE);

  colon = strrchr (spec, ':');
  if (colon == NULL || colon == spec || *(colon + 1) == '\0')
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		   "invalid debug-server bind '%s' (expected HOST:PORT)",
		   spec);
      return FALSE;
    }

  port = strtoul (colon + 1, &end, 10);
  if (end == colon + 1 || *end != '\0' || port > 65535)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		   "invalid debug-server port in '%s'", spec);
      return FALSE;
    }

  host = g_strndup (spec, (gsize) (colon - spec));
  if (*host == '\0')
    {
      g_free (host);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		   "empty host in debug-server bind '%s'", spec);
      return FALSE;
    }

  *host_out = host;
  *port_out = (guint16) port;
  return TRUE;
}

static void debug_force_tcp_shutdown (GDBusConnection * conn);

/*
 * Drop a debug client after I/O failure, half-close, or slow consumer.
 * Safe if already removed by the "closed" handler. Caller may hold priv->lock
 * (g_mutex is not recursive — drop must not take lock again).
 */
static void
debug_drop_connection_unlocked (STCoreDebug * self, GDBusConnection * conn,
				const gchar * why)
{
  STCoreDebugPrivate *priv;
  gboolean removed;

  if (self == NULL || conn == NULL)
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  if (priv->connections == NULL)
    return;

  g_object_ref (conn);
  removed = g_ptr_array_remove (priv->connections, conn);
  g_signal_handlers_disconnect_by_data (conn, self);
  if (!g_dbus_connection_is_closed (conn))
    g_dbus_connection_close (conn, NULL, NULL, NULL);
  debug_force_tcp_shutdown (conn);
  if (removed)
    LOGI ("debug-server: dropping client (%s)", why != NULL ? why : "error");
  g_object_unref (conn);
}

static void
debug_drop_connection (STCoreDebug * self, GDBusConnection * conn,
		       const gchar * why)
{
  STCoreDebugPrivate *priv;

  if (self == NULL || conn == NULL)
    return;
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  debug_drop_connection_unlocked (self, conn, why);
  g_mutex_unlock (&priv->lock);
}

static gboolean
connection_send_queue_bytes (GDBusConnection * conn, gint * out_queued)
{
#ifdef __linux__
  GIOStream *stream;
  GSocket *sock;
  gint fd;
  int queued = 0;

  if (out_queued)
    *out_queued = 0;
  stream = g_dbus_connection_get_stream (conn);
  if (!G_IS_SOCKET_CONNECTION (stream))
    return FALSE;
  sock = g_socket_connection_get_socket (G_SOCKET_CONNECTION (stream));
  if (sock == NULL)
    return FALSE;
  fd = g_socket_get_fd (sock);
  if (fd < 0)
    return FALSE;
  if (ioctl (fd, TIOCOUTQ, &queued) != 0)
    return FALSE;
  if (out_queued)
    *out_queued = queued;
  return TRUE;
#else
  (void) conn;
  if (out_queued)
    *out_queued = 0;
  return FALSE;
#endif
}

static gboolean
connection_is_slow (GDBusConnection * conn)
{
  gint queued = 0;

  if (!connection_send_queue_bytes (conn, &queued))
    return FALSE;
  return queued > DEBUG_SLOW_SEND_BYTES;
}

/*
 * Detect peer half-close / hangup that leaves the TCP socket in CLOSE-WAIT
 * while GDBus still reports is_closed=FALSE (no "closed" signal yet).
 * G_IO_IN alone is not enough (pending D-Bus traffic); peek EOF under Unix.
 */
static gboolean
connection_peer_gone (GDBusConnection * conn)
{
  GIOStream *stream;
  GSocket *sock;
  GIOCondition cond;

  if (conn == NULL || g_dbus_connection_is_closed (conn))
    return TRUE;

  stream = g_dbus_connection_get_stream (conn);
  if (!G_IS_SOCKET_CONNECTION (stream))
    return FALSE;
  sock = g_socket_connection_get_socket (G_SOCKET_CONNECTION (stream));
  if (sock == NULL)
    return FALSE;

  cond = g_socket_condition_check (sock, G_IO_IN | G_IO_HUP | G_IO_ERR);
  if (cond & (G_IO_HUP | G_IO_ERR))
    return TRUE;

#ifdef G_OS_UNIX
  if (cond & G_IO_IN)
    {
      gint fd = g_socket_get_fd (sock);
      gchar buf[1];
      ssize_t n;

      if (fd < 0)
	return FALSE;
      n = recv (fd, buf, 1, MSG_PEEK | MSG_DONTWAIT);
      if (n == 0)
	return TRUE;
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
	return TRUE;
    }
#endif

  return FALSE;
}

static void
broadcast_signal_on_listen_thread (STCoreDebug * self,
				   const gchar * signal_name,
				   GVariant * parameters)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  gint i;

  g_mutex_lock (&priv->lock);
  for (i = (gint) priv->connections->len - 1; i >= 0; i--)
    {
      GDBusConnection *conn = priv->connections->pdata[i];
      GError *error = NULL;
      gint queued = 0;

      if (g_dbus_connection_is_closed (conn))
	{
	  debug_drop_connection_unlocked (self, conn, "already closed");
	  continue;
	}

      if (!debug_conn_is_authenticated (priv, conn))
	continue;

      if (connection_peer_gone (conn))
	{
	  debug_drop_connection_unlocked (self, conn, "peer half-close");
	  continue;
	}

      if (connection_send_queue_bytes (conn, &queued)
	  && queued > DEBUG_SLOW_SEND_BYTES)
	{
	  LOGI ("debug-server: client slow before emit %s (queued=%d)",
		signal_name, queued);
	  debug_drop_connection_unlocked (self, conn, "slow consumer");
	  continue;
	}

      if (!g_dbus_connection_emit_signal (conn, NULL,
					  ST_CORE_DEBUG_OBJECT_PATH,
					  ST_CORE_DEBUG_INTERFACE,
					  signal_name,
					  g_variant_ref (parameters), &error))
	{
	  LOGI ("debug-server: emit %s failed: %s", signal_name,
		error != NULL ? error->message : "?");
	  g_clear_error (&error);
	  debug_drop_connection_unlocked (self, conn, "emit failed");
	  continue;
	}

      if (connection_is_slow (conn))
	{
	  LOGI ("debug-server: client slow after emit %s", signal_name);
	  debug_drop_connection_unlocked (self, conn, "slow consumer");
	}
    }
  g_mutex_unlock (&priv->lock);
}

typedef struct
{
  STCoreDebug *self;
  gchar *signal_name;
  GVariant *parameters;
} BroadcastJob;

static gboolean
broadcast_signal_idle (gpointer data)
{
  BroadcastJob *job = data;

  broadcast_signal_on_listen_thread (job->self, job->signal_name,
				     job->parameters);
  g_object_unref (job->self);
  g_free (job->signal_name);
  g_variant_unref (job->parameters);
  g_free (job);
  return G_SOURCE_REMOVE;
}

/*
 * Deliver every signal to every live client. Always marshals onto the debug
 * listen thread when needed (never drops because the engine thread is busy).
 * Dead / slow clients are removed so they cannot stall the debug thread.
 */
static void
broadcast_signal (STCoreDebug * self, const gchar * signal_name,
		  GVariant * parameters)
{
  STCoreDebugPrivate *priv;
  BroadcastJob *job;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || parameters == NULL)
    {
      if (parameters)
	g_variant_unref (g_variant_ref_sink (parameters));
      return;
    }

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  parameters = g_variant_ref_sink (parameters);

  if (priv->listen_context == NULL)
    {
      g_variant_unref (parameters);
      return;
    }

  if (g_main_context_is_owner (priv->listen_context))
    {
      broadcast_signal_on_listen_thread (self, signal_name, parameters);
      g_variant_unref (parameters);
      return;
    }

  job = g_new0 (BroadcastJob, 1);
  job->self = g_object_ref (self);
  job->signal_name = g_strdup (signal_name);
  job->parameters = parameters;	/* ownership moved */
  g_main_context_invoke (priv->listen_context, broadcast_signal_idle, job);
}

static gboolean
debug_watchdog_cb (gpointer data)
{
  STCoreDebug *self = data;
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  gint i;

  g_mutex_lock (&priv->lock);
  for (i = (gint) priv->connections->len - 1; i >= 0; i--)
    {
      GDBusConnection *conn = priv->connections->pdata[i];

      if (g_dbus_connection_is_closed (conn))
	debug_drop_connection_unlocked (self, conn, "watchdog closed");
      else if (connection_peer_gone (conn))
	debug_drop_connection_unlocked (self, conn, "peer half-close");
      else if (connection_is_slow (conn))
	debug_drop_connection_unlocked (self, conn, "watchdog slow");
    }
  g_mutex_unlock (&priv->lock);
  return G_SOURCE_CONTINUE;
}

static void
peers_upsert (STCoreDebugPrivate * priv, const gchar * name,
	      const gchar * address, guint16 port, guint state)
{
  DebugPeer *peer;

  peer = g_hash_table_lookup (priv->peers, name);
  if (peer == NULL)
    {
      peer = g_new0 (DebugPeer, 1);
      g_hash_table_insert (priv->peers, g_strdup (name), peer);
    }

  g_free (peer->address);
  peer->address = g_strdup (address ? address : "");
  peer->port = port;
  peer->state = state;
}

void
st_core_debug_sync_plant_counts (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;
  STCore *core;
  guint n_inputs = 0;
  guint n_outputs = 0;
  guint n_pending = 0;
  guint n_variables = 0;

  if (self == NULL || !ST_IS_CORE_DEBUG (self))
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  core = priv->core;
  if (core != NULL)
    {
      if (core->all_inputs)
	n_inputs = g_hash_table_size (core->all_inputs);
      if (core->all_outputs)
	n_outputs = g_hash_table_size (core->all_outputs);
      if (core->pending_clients)
	n_pending = g_hash_table_size (core->pending_clients);
      if (core->engine != NULL && core->engine->variables != NULL)
	n_variables = g_hash_table_size (core->engine->variables);
    }

  g_mutex_lock (&priv->lock);
  priv->cached_n_inputs = n_inputs;
  priv->cached_n_outputs = n_outputs;
  priv->cached_n_pending = n_pending;
  priv->cached_n_variables = n_variables;
  g_mutex_unlock (&priv->lock);
}

static void
handle_get_status (STCoreDebug * self, GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  STCore *core = priv->core;
  GVariantBuilder builder;
  guint n_peers = 0;
  guint n_pending = 0;
  guint n_inputs = 0;
  guint n_outputs = 0;
  guint n_variables = 0;
  gboolean no_discovery = FALSE;
  const gchar *rules_file = "";
  const gchar *srvmatch = "";

  /* Never walk engine hashes on the debug thread — use snapshots only. */
  if (core != NULL)
    {
      no_discovery = core->no_discovery;
      if (core->rules_file)
	rules_file = core->rules_file;
      if (core->srvmatch)
	srvmatch = core->srvmatch;
    }

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "debug-api-version",
			 g_variant_new_uint32 (ST_CORE_DEBUG_API_VERSION));
  g_variant_builder_add (&builder, "{sv}", "auth-required",
			 g_variant_new_boolean (!priv->auth_open));
  g_variant_builder_add (&builder, "{sv}", "package",
			 g_variant_new_string (PACKAGE));
  g_variant_builder_add (&builder, "{sv}", "version",
			 g_variant_new_string (VERSION));
  g_variant_builder_add (&builder, "{sv}", "rules-file",
			 g_variant_new_string (rules_file));
  g_variant_builder_add (&builder, "{sv}", "service-match",
			 g_variant_new_string (srvmatch));
  g_variant_builder_add (&builder, "{sv}", "bind-host",
			 g_variant_new_string (priv->
					       bind_host ? priv->bind_host :
					       ""));
  g_variant_builder_add (&builder, "{sv}", "bind-port",
			 g_variant_new_uint16 (priv->bind_port));
  g_variant_builder_add (&builder, "{sv}", "client-address",
			 g_variant_new_string (priv->
					       client_address ?
					       priv->client_address : ""));
  g_mutex_lock (&priv->lock);
  if (priv->peers)
    n_peers = g_hash_table_size (priv->peers);
  n_pending = priv->cached_n_pending;
  n_inputs = priv->cached_n_inputs;
  n_outputs = priv->cached_n_outputs;
  n_variables = priv->cached_n_variables;
  g_variant_builder_add (&builder, "{sv}", "peers",
			 g_variant_new_uint32 (n_peers));
  g_variant_builder_add (&builder, "{sv}", "pending-peers",
			 g_variant_new_uint32 (n_pending));
  g_variant_builder_add (&builder, "{sv}", "inputs",
			 g_variant_new_uint32 (n_inputs));
  g_variant_builder_add (&builder, "{sv}", "outputs",
			 g_variant_new_uint32 (n_outputs));
  g_variant_builder_add (&builder, "{sv}", "variables",
			 g_variant_new_uint32 (n_variables));
  g_variant_builder_add (&builder, "{sv}", "debug-clients",
			 g_variant_new_uint32 (priv->connections ?
					       priv->connections->len : 0));
  g_variant_builder_add (&builder, "{sv}", "no-discovery",
			 g_variant_new_boolean (no_discovery));
  g_variant_builder_add (&builder, "{sv}", "paused",
			 g_variant_new_boolean (priv->paused));
  g_variant_builder_add (&builder, "{sv}", "stop-reason",
			 g_variant_new_string (priv->
					       stop_reason ? priv->stop_reason
					       : ""));
  g_variant_builder_add (&builder, "{sv}", "stop-id",
			 g_variant_new_string (priv->
					       stop_id ? priv->stop_id : ""));
  g_variant_builder_add (&builder, "{sv}", "breakpoints",
			 g_variant_new_uint32 (g_hash_table_size
					       (priv->breakpoints)));
  g_variant_builder_add (&builder, "{sv}", "watchpoints",
			 g_variant_new_uint32 (g_hash_table_size
					       (priv->watchpoints)));
  g_mutex_unlock (&priv->lock);

  /* Task pool: manager getters take their own lock (safe on debug thread). */
  {
    guint task_pending = 0;
    guint task_timed_out = 0;
    guint task_queue_depth = 0;
    guint task_front = 0;
    guint task_back = 0;

    if (core != NULL && core->task_manager != NULL)
      {
	guint64 timed64;

	task_pending =
	  st_core_task_manager_get_pending_count (core->task_manager);
	timed64 =
	  st_core_task_manager_get_timed_out_count (core->task_manager);
	task_timed_out =
	  timed64 > G_MAXUINT32 ? G_MAXUINT32 : (guint) timed64;
	task_queue_depth =
	  st_core_task_manager_get_queue_depth (core->task_manager);
	task_front =
	  st_core_task_manager_get_front_threads (core->task_manager);
	task_back =
	  st_core_task_manager_get_back_threads (core->task_manager);
      }

    g_variant_builder_add (&builder, "{sv}", "task-pending",
			   g_variant_new_uint32 (task_pending));
    g_variant_builder_add (&builder, "{sv}", "task-timed-out",
			   g_variant_new_uint32 (task_timed_out));
    g_variant_builder_add (&builder, "{sv}", "task-queue-depth",
			   g_variant_new_uint32 (task_queue_depth));
    g_variant_builder_add (&builder, "{sv}", "task-front-threads",
			   g_variant_new_uint32 (task_front));
    g_variant_builder_add (&builder, "{sv}", "task-back-threads",
			   g_variant_new_uint32 (task_back));
  }

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(a{sv})", &builder));
}

static void
handle_list_peers (STCoreDebug * self, GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  GVariantBuilder builder;
  GHashTableIter iter;
  gpointer key, value;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ssuu)"));

  g_mutex_lock (&priv->lock);
  g_hash_table_iter_init (&iter, priv->peers);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      const gchar *name = key;
      DebugPeer *peer = value;

      g_variant_builder_add (&builder, "(ssuu)", name,
			     peer->address ? peer->address : "",
			     (guint) peer->port, peer->state);
    }
  g_mutex_unlock (&priv->lock);

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(a(ssuu))",
							&builder));
}

static STInput *lookup_input (STCore * core, const gchar * id);
static STOutput *lookup_output (STCore * core, const gchar * id);

static void
handle_list_inputs (STCoreDebug * self, GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  STCore *core = priv->core;
  GVariantBuilder builder;
  GHashTableIter iter;
  gpointer key, value;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{s(siddddt)}"));
  if (core != NULL && core->all_inputs != NULL)
    {
      g_hash_table_iter_init (&iter, core->all_inputs);
      while (g_hash_table_iter_next (&iter, &key, &value))
	{
	  const gchar *id = key;
	  STInput *in = lookup_input (core, id);

	  if (in == NULL)
	    continue;
	  /* Dict key is the all_inputs id (same as SetInput / signals). */
	  g_variant_builder_add (&builder, "{s(siddddt)}",
				 id,
				 st_input_get_description (in),
				 st_input_get_unit (in),
				 st_input_get_min (in),
				 st_input_get_max (in),
				 st_input_get_step (in),
				 st_input_get_val (in),
				 st_input_get_flags (in));
	}
    }

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(a{s(siddddt)})",
							&builder));
}

static void
handle_list_outputs (STCoreDebug * self, GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  STCore *core = priv->core;
  GVariantBuilder builder;
  GHashTableIter iter;
  gpointer key, value;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{s(siddddt)}"));
  if (core != NULL && core->all_outputs != NULL)
    {
      g_hash_table_iter_init (&iter, core->all_outputs);
      while (g_hash_table_iter_next (&iter, &key, &value))
	{
	  const gchar *id = key;
	  STOutput *out = lookup_output (core, id);

	  if (out == NULL)
	    continue;
	  g_variant_builder_add (&builder, "{s(siddddt)}",
				 id,
				 st_output_get_description (out),
				 st_output_get_unit (out),
				 st_output_get_min (out),
				 st_output_get_max (out),
				 st_output_get_step (out),
				 st_output_get_val (out),
				 st_output_get_flags (out));
	}
    }

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(a{s(siddddt)})",
							&builder));
}

static void
handle_list_variables (STCoreDebug * self, GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  STCore *core = priv->core;
  GVariantBuilder builder;
  GHashTableIter iter;
  gpointer key, value;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{s(sd)}"));
  if (core != NULL && core->engine != NULL && core->engine->variables != NULL)
    {
      g_hash_table_iter_init (&iter, core->engine->variables);
      while (g_hash_table_iter_next (&iter, &key, &value))
	{
	  STVar *var = value;
	  g_autoptr (GString) s = g_string_new ("");
	  const gchar *expr;
	  gdouble v = 0;

	  expr = expr_describe (st_var_get_value (var), s);
	  expr_eval (st_var_get_value (var), core->all_inputs,
		     core->all_outputs, core->engine->variables, &v, NULL);
	  g_variant_builder_add (&builder, "{s(sd)}",
				 st_var_get_name (var), expr ? expr : "", v);
	}
    }

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(a{s(sd)})",
							&builder));
}

static void
handle_set_input (STCoreDebug * self, GVariant * parameters,
		  GDBusMethodInvocation * invocation)
{
  const gchar *id = NULL;
  gdouble value = 0;
  guint64 flags = 0;
  GError *error = NULL;
  gboolean ok;

  g_variant_get (parameters, "(&sdt)", &id, &value, &flags);
  ok = st_core_debug_set_input (self, id, value, flags, &error);
  if (!ok)
    LOGD ("debug-server SetInput %s failed: %s", id,
	  error ? error->message : "unknown");
  g_clear_error (&error);

  /* Match org.starter.Service SetOutput style: 1 = success, 0 = failure. */
  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(i)", ok ? 1 : 0));
}

static void
handle_set_output (STCoreDebug * self, GVariant * parameters,
		   GDBusMethodInvocation * invocation)
{
  const gchar *id = NULL;
  gdouble value = 0;
  guint64 flags = 0;
  GError *error = NULL;
  gboolean ok;

  g_variant_get (parameters, "(&sdt)", &id, &value, &flags);
  ok = st_core_debug_set_output (self, id, value, flags, &error);
  if (!ok)
    LOGD ("debug-server SetOutput %s failed: %s", id,
	  error ? error->message : "unknown");
  g_clear_error (&error);

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(i)", ok ? 1 : 0));
}

static gboolean
debug_require_authenticated (STCoreDebug * self,
			     GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  GDBusConnection *conn = g_dbus_method_invocation_get_connection (invocation);

  if (debug_conn_is_authenticated (priv, conn))
    return TRUE;

  g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
					 G_DBUS_ERROR_ACCESS_DENIED,
					 "authentication required");
  return FALSE;
}

static void
handle_authenticate (STCoreDebug * self, GVariant * parameters,
		     GDBusMethodInvocation * invocation)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  GDBusConnection *conn = g_dbus_method_invocation_get_connection (invocation);
  const gchar *token = NULL;
  gboolean ok;

  g_variant_get (parameters, "(&s)", &token);

  g_mutex_lock (&priv->lock);
  if (priv->auth_open)
    ok = TRUE;
  else if (debug_conn_is_authenticated (priv, conn))
    ok = TRUE;
  else
    ok = debug_token_digest_ok (priv, token);

  if (ok && !priv->auth_open)
    debug_conn_set_authenticated (conn, TRUE);
  g_mutex_unlock (&priv->lock);

  g_dbus_method_invocation_return_value (invocation,
					 g_variant_new ("(b)", ok));

  if (!ok)
    {
      LOGW ("debug-server: Authenticate failed; dropping client");
      g_mutex_lock (&priv->lock);
      debug_drop_connection_unlocked (self, conn, "auth-failed");
      g_mutex_unlock (&priv->lock);
    }
  else if (!priv->auth_open)
    LOGI ("debug-server: client authenticated");
}

static void
handle_method_call_dispatch (STCoreDebug * self, const gchar * method_name,
			     GVariant * parameters,
			     GDBusMethodInvocation * invocation)
{
  LOGD ("debug-server method %s", method_name);

  if (g_strcmp0 (method_name, "Authenticate") == 0)
    {
      handle_authenticate (self, parameters, invocation);
      return;
    }

  if (!debug_require_authenticated (self, invocation))
    return;

  if (g_strcmp0 (method_name, "GetStatus") == 0)
    handle_get_status (self, invocation);
  else if (g_strcmp0 (method_name, "ListPeers") == 0)
    handle_list_peers (self, invocation);
  else if (g_strcmp0 (method_name, "ListInputs") == 0)
    handle_list_inputs (self, invocation);
  else if (g_strcmp0 (method_name, "ListOutputs") == 0)
    handle_list_outputs (self, invocation);
  else if (g_strcmp0 (method_name, "ListVariables") == 0)
    handle_list_variables (self, invocation);
  else if (g_strcmp0 (method_name, "SetInput") == 0)
    handle_set_input (self, parameters, invocation);
  else if (g_strcmp0 (method_name, "SetOutput") == 0)
    handle_set_output (self, parameters, invocation);
  else if (g_strcmp0 (method_name, "AddBreakpoint") == 0)
    {
      const gchar *id = NULL;
      GError *error = NULL;
      guint handle;

      g_variant_get (parameters, "(&s)", &id);
      handle = st_core_debug_add_breakpoint (self, id, &error);
      g_clear_error (&error);
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(u)", handle));
    }
  else if (g_strcmp0 (method_name, "RemoveBreakpoint") == 0)
    {
      guint handle = 0;
      GError *error = NULL;
      gboolean ok;

      g_variant_get (parameters, "(u)", &handle);
      ok = st_core_debug_remove_breakpoint (self, handle, &error);
      g_clear_error (&error);
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(b)", ok));
    }
  else if (g_strcmp0 (method_name, "ListBreakpoints") == 0)
    {
      STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
      GVariantBuilder builder;
      GHashTableIter iter;
      gpointer key, value;

      g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(us)"));
      g_mutex_lock (&priv->lock);
      g_hash_table_iter_init (&iter, priv->breakpoints);
      while (g_hash_table_iter_next (&iter, &key, &value))
	{
	  DebugPoint *point = value;

	  g_variant_builder_add (&builder, "(us)", point->handle, point->id);
	}
      g_mutex_unlock (&priv->lock);
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(a(us))",
							    &builder));
    }
  else if (g_strcmp0 (method_name, "AddWatchpoint") == 0)
    {
      const gchar *id = NULL;
      GError *error = NULL;
      guint handle;

      g_variant_get (parameters, "(&s)", &id);
      handle = st_core_debug_add_watchpoint (self, id, &error);
      g_clear_error (&error);
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(u)", handle));
    }
  else if (g_strcmp0 (method_name, "RemoveWatchpoint") == 0)
    {
      guint handle = 0;
      GError *error = NULL;
      gboolean ok;

      g_variant_get (parameters, "(u)", &handle);
      ok = st_core_debug_remove_watchpoint (self, handle, &error);
      g_clear_error (&error);
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(b)", ok));
    }
  else if (g_strcmp0 (method_name, "ListWatchpoints") == 0)
    {
      STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
      GVariantBuilder builder;
      GHashTableIter iter;
      gpointer key, value;

      g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(us)"));
      g_mutex_lock (&priv->lock);
      g_hash_table_iter_init (&iter, priv->watchpoints);
      while (g_hash_table_iter_next (&iter, &key, &value))
	{
	  DebugPoint *point = value;

	  g_variant_builder_add (&builder, "(us)", point->handle, point->id);
	}
      g_mutex_unlock (&priv->lock);
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(a(us))",
							    &builder));
    }
  else if (g_strcmp0 (method_name, "Continue") == 0)
    {
      st_core_debug_continue (self);
      g_dbus_method_invocation_return_value (invocation, NULL);
    }
  else if (g_strcmp0 (method_name, "GetPaused") == 0)
    {
      g_dbus_method_invocation_return_value (invocation,
					     g_variant_new ("(b)",
							    st_core_debug_is_paused
							    (self)));
    }
  else
    g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
					   G_DBUS_ERROR_UNKNOWN_METHOD,
					   "Unknown method %s", method_name);
}

typedef struct
{
  STCoreDebug *self;
  gchar *method_name;
  GVariant *parameters;
  GDBusMethodInvocation *invocation;
  gint ref_count;
  gint claimed;			/* 0 = free, 1 = engine or timeout took it */
  guint timeout_id;
} MethodJob;

static void
method_job_unref (MethodJob * job)
{
  if (job == NULL)
    return;
  if (!g_atomic_int_dec_and_test (&job->ref_count))
    return;

  if (job->timeout_id != 0)
    {
      g_source_remove (job->timeout_id);
      job->timeout_id = 0;
    }
  g_object_unref (job->self);
  g_free (job->method_name);
  if (job->parameters)
    g_variant_unref (job->parameters);
  g_object_unref (job->invocation);
  g_free (job);
}

static gboolean
method_on_engine_idle (gpointer data)
{
  MethodJob *job = data;

  if (g_atomic_int_compare_and_exchange (&job->claimed, 0, 1))
    {
      if (job->timeout_id != 0)
	{
	  g_source_remove (job->timeout_id);
	  job->timeout_id = 0;
	}
      handle_method_call_dispatch (job->self, job->method_name,
				   job->parameters, job->invocation);
    }
  method_job_unref (job);
  return G_SOURCE_REMOVE;
}

static gboolean
method_engine_timeout_cb (gpointer data)
{
  MethodJob *job = data;

  job->timeout_id = 0;
  if (g_atomic_int_compare_and_exchange (&job->claimed, 0, 1))
    {
      /* LOGD: expected under engine load; clients see G_IO_ERROR_TIMED_OUT. */
      LOGD ("debug-server: engine busy, %s timed out after %d ms",
	    job->method_name, DEBUG_ENGINE_METHOD_TIMEOUT_MS);
      g_dbus_method_invocation_return_error (job->invocation, G_IO_ERROR,
					     G_IO_ERROR_TIMED_OUT,
					     "engine busy (debug method %s timed out after %d ms)",
					     job->method_name,
					     DEBUG_ENGINE_METHOD_TIMEOUT_MS);
    }
  method_job_unref (job);
  return G_SOURCE_REMOVE;
}

static gboolean
method_needs_engine (const gchar * method_name)
{
  /*
   * Only plant mutations / full I/O+VAR snapshots need the engine thread.
   * GetStatus / ListPeers / breakpoints stay on the debug thread so a busy
   * engine (MySQL, rule storm) cannot block debugger attach / explain.
   */
  return g_strcmp0 (method_name, "ListInputs") == 0
    || g_strcmp0 (method_name, "ListOutputs") == 0
    || g_strcmp0 (method_name, "ListVariables") == 0
    || g_strcmp0 (method_name, "SetInput") == 0
    || g_strcmp0 (method_name, "SetOutput") == 0;
}

static void
handle_method_call (GDBusConnection * connection,
		    const gchar * sender,
		    const gchar * object_path,
		    const gchar * interface_name,
		    const gchar * method_name,
		    GVariant * parameters,
		    GDBusMethodInvocation * invocation, gpointer user_data)
{
  STCoreDebug *self = user_data;
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  (void) connection;
  (void) sender;
  (void) object_path;
  (void) interface_name;

  if (method_needs_engine (method_name) && priv->engine_context != NULL
      && !g_main_context_is_owner (priv->engine_context))
    {
      MethodJob *job = g_new0 (MethodJob, 1);

      /*
       * Async marshal: do not block the debug listen thread waiting for the
       * engine (that recreated the explain TCP-wait starvation). Ref=2 for
       * engine idle + timeout; whichever claims first answers the invocation.
       */
      job->self = g_object_ref (self);
      job->method_name = g_strdup (method_name);
      job->parameters =
	parameters != NULL ? g_variant_ref (parameters) : NULL;
      job->invocation = g_object_ref (invocation);
      job->ref_count = 2;
      job->claimed = 0;
      job->timeout_id =
	g_timeout_add (DEBUG_ENGINE_METHOD_TIMEOUT_MS,
		       method_engine_timeout_cb, job);
      g_main_context_invoke (priv->engine_context, method_on_engine_idle,
			     job);
      return;
    }

  handle_method_call_dispatch (self, method_name, parameters, invocation);
}

static const GDBusInterfaceVTable interface_vtable = {
  handle_method_call,
  NULL,
  NULL,
};

static void
debug_force_tcp_shutdown (GDBusConnection * conn)
{
  GIOStream *stream;
  GSocket *sock;

  if (conn == NULL)
    return;

  stream = g_dbus_connection_get_stream (conn);
  if (!G_IS_SOCKET_CONNECTION (stream))
    return;
  sock = g_socket_connection_get_socket (G_SOCKET_CONNECTION (stream));
  if (sock == NULL)
    return;

  /* GDBus may report is_closed while the TCP fd is still in CLOSE-WAIT. */
  g_socket_shutdown (sock, TRUE, TRUE, NULL);
  g_socket_close (sock, NULL);
}

static void
connection_closed (GDBusConnection * connection,
		   gboolean remote_peer_vanished, GError * error,
		   gpointer user_data)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (user_data);

  if (remote_peer_vanished)
    LOGI ("debug-server: client vanished%s%s",
	  error != NULL ? ": " : "", error != NULL ? error->message : "");
  else
    LOGD ("debug-server: client disconnected%s%s",
	  error != NULL ? ": " : "", error != NULL ? error->message : "");

  g_mutex_lock (&priv->lock);
  g_signal_handlers_disconnect_by_data (connection, user_data);
  if (!g_dbus_connection_is_closed (connection))
    g_dbus_connection_close (connection, NULL, NULL, NULL);
  debug_force_tcp_shutdown (connection);
  g_ptr_array_remove (priv->connections, connection);
  g_mutex_unlock (&priv->lock);
}

static gboolean
on_new_connection (GDBusServer * server, GDBusConnection * connection,
		   gpointer user_data)
{
  STCoreDebug *self = user_data;
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  guint registration_id;
  GError *error = NULL;

  (void) server;

  LOGI ("debug-server: client connected%s",
	priv->auth_open ? "" : " (auth required)");

  g_object_ref (connection);
  debug_conn_set_authenticated (connection, priv->auth_open);
  g_mutex_lock (&priv->lock);
  g_ptr_array_add (priv->connections, connection);
  g_mutex_unlock (&priv->lock);

  g_signal_connect (connection, "closed", G_CALLBACK (connection_closed),
		    self);

  registration_id =
    g_dbus_connection_register_object (connection,
				       ST_CORE_DEBUG_OBJECT_PATH,
				       priv->
				       introspection_data->interfaces[0],
				       &interface_vtable, self, NULL, &error);
  if (registration_id == 0)
    {
      LOGE ("debug-server: register_object failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      g_mutex_lock (&priv->lock);
      g_ptr_array_remove (priv->connections, connection);
      g_mutex_unlock (&priv->lock);
      return FALSE;
    }

  return TRUE;
}

static void
st_core_debug_dispose (GObject * object)
{
  st_core_debug_stop (ST_CORE_DEBUG (object));
  G_OBJECT_CLASS (st_core_debug_parent_class)->dispose (object);
}

static void
st_core_debug_finalize (GObject * object)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (object);

  g_clear_pointer (&priv->connections, g_ptr_array_unref);
  g_clear_pointer (&priv->peers, g_hash_table_unref);
  g_clear_pointer (&priv->breakpoints, g_hash_table_unref);
  g_clear_pointer (&priv->watchpoints, g_hash_table_unref);
  g_clear_pointer (&priv->var_last_values, g_hash_table_unref);
  g_clear_pointer (&priv->introspection_data, g_dbus_node_info_unref);
  g_clear_pointer (&priv->listen_context, g_main_context_unref);
  g_clear_pointer (&priv->engine_context, g_main_context_unref);
  g_clear_pointer (&priv->loop, g_main_loop_unref);
  g_clear_pointer (&priv->bind_host, g_free);
  g_clear_pointer (&priv->client_address, g_free);
  g_clear_pointer (&priv->stop_reason, g_free);
  g_clear_pointer (&priv->stop_id, g_free);
  if (priv->auth_token != NULL)
    {
      memset (priv->auth_token, 0, strlen (priv->auth_token));
      g_clear_pointer (&priv->auth_token, g_free);
    }
  if (priv->auth_digest != NULL)
    {
      memset (priv->auth_digest, 0, priv->auth_digest_len);
      g_clear_pointer (&priv->auth_digest, g_free);
    }
  g_clear_error (&priv->thread_start_error);
  g_mutex_clear (&priv->lock);
  g_mutex_clear (&priv->life_mutex);
  g_cond_clear (&priv->life_cond);
  priv->core = NULL;

  G_OBJECT_CLASS (st_core_debug_parent_class)->finalize (object);
}

static void
st_core_debug_class_init (STCoreDebugClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->dispose = st_core_debug_dispose;
  gobject_class->finalize = st_core_debug_finalize;
}

static void
st_core_debug_init (STCoreDebug * self)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  priv->core = NULL;
  priv->server = NULL;
  priv->connections = g_ptr_array_new_full (0, g_object_unref);
  priv->peers =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, debug_peer_free);
  priv->breakpoints =
    g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
			   debug_point_free);
  priv->watchpoints =
    g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
			   debug_point_free);
  priv->var_last_values =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  priv->next_handle = 1;
  priv->paused = FALSE;
  priv->stop_reason = NULL;
  priv->stop_id = NULL;
  priv->stop_value = 0;
  priv->stop_handle = 0;
  priv->introspection_data =
    g_dbus_node_info_new_for_xml (introspection_xml, NULL);
  priv->listen_context = NULL;
  priv->engine_context = NULL;
  priv->loop = NULL;
  priv->thread = NULL;
  priv->thread_ready = FALSE;
  priv->thread_start_ok = FALSE;
  priv->thread_start_error = NULL;
  priv->watchdog_id = 0;
  g_mutex_init (&priv->lock);
  g_mutex_init (&priv->life_mutex);
  g_cond_init (&priv->life_cond);
  priv->bind_host = NULL;
  priv->bind_port = 0;
  priv->client_address = NULL;
  priv->auth_token = NULL;
  priv->auth_digest = NULL;
  priv->auth_digest_len = 0;
  priv->auth_open = TRUE;
}

static gboolean
debug_digest_equals (const guchar * a, const guchar * b, gsize len)
{
  guchar acc = 0;
  gsize i;

  for (i = 0; i < len; i++)
    acc |= (guchar) (a[i] ^ b[i]);
  return acc == 0;
}

static void
debug_update_auth_digest (STCoreDebugPrivate * priv)
{
  g_clear_pointer (&priv->auth_digest, g_free);
  priv->auth_digest_len = 0;
  priv->auth_open = (priv->auth_token == NULL || priv->auth_token[0] == '\0');

  if (priv->auth_open)
    return;

  {
    GChecksum *cs = g_checksum_new (G_CHECKSUM_SHA256);
    gsize digest_len = g_checksum_type_get_length (G_CHECKSUM_SHA256);
    guchar *digest;

    g_checksum_update (cs, (const guchar *) priv->auth_token,
		       (gssize) strlen (priv->auth_token));
    digest = g_malloc (digest_len);
    g_checksum_get_digest (cs, digest, &digest_len);
    g_checksum_free (cs);
    priv->auth_digest = digest;
    priv->auth_digest_len = digest_len;
  }
}

static gboolean
debug_token_digest_ok (STCoreDebugPrivate * priv, const gchar * token)
{
  guchar digest[32];
  gsize digest_len = sizeof digest;
  GChecksum *cs;

  if (priv->auth_open)
    return TRUE;
  if (token == NULL || priv->auth_digest == NULL
      || priv->auth_digest_len != 32)
    return FALSE;

  cs = g_checksum_new (G_CHECKSUM_SHA256);
  g_checksum_update (cs, (const guchar *) token, (gssize) strlen (token));
  memset (digest, 0, sizeof digest);
  g_checksum_get_digest (cs, digest, &digest_len);
  g_checksum_free (cs);

  if (digest_len != priv->auth_digest_len)
    return FALSE;

  return debug_digest_equals (digest, priv->auth_digest, digest_len);
}

static gboolean
debug_conn_is_authenticated (STCoreDebugPrivate * priv,
			     GDBusConnection * conn)
{
  if (priv->auth_open)
    return TRUE;
  if (conn == NULL)
    return FALSE;
  return GPOINTER_TO_INT (g_object_get_data (G_OBJECT (conn),
					     DEBUG_CONN_AUTH_KEY)) != 0;
}

static void
debug_conn_set_authenticated (GDBusConnection * conn, gboolean ok)
{
  if (conn == NULL)
    return;
  g_object_set_data (G_OBJECT (conn), DEBUG_CONN_AUTH_KEY,
		     GINT_TO_POINTER (ok ? 1 : 0));
}

void
st_core_debug_set_auth_token (STCoreDebug * self, const gchar * token)
{
  STCoreDebugPrivate *priv;

  g_return_if_fail (ST_IS_CORE_DEBUG (self));
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  g_mutex_lock (&priv->lock);
  g_free (priv->auth_token);
  if (token == NULL || token[0] == '\0')
    priv->auth_token = NULL;
  else
    priv->auth_token = g_strdup (token);
  debug_update_auth_digest (priv);
  g_mutex_unlock (&priv->lock);
}

gchar *
st_core_debug_get_auth_token (const STCoreDebug * self)
{
  STCoreDebugPrivate *priv;
  gchar *copy = NULL;

  g_return_val_if_fail (ST_IS_CORE_DEBUG ((STCoreDebug *) self), NULL);
  priv = ST_CORE_DEBUG_GET_PRIVATE ((STCoreDebug *) self);

  g_mutex_lock (&priv->lock);
  if (priv->auth_token != NULL)
    copy = g_strdup (priv->auth_token);
  g_mutex_unlock (&priv->lock);
  return copy;
}

STCoreDebug *
st_core_debug_new (STCore * core)
{
  STCoreDebug *self;
  STCoreDebugPrivate *priv;

  g_return_val_if_fail (core != NULL, NULL);

  self = g_object_new (ST_TYPE_CORE_DEBUG, NULL);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  priv->core = core;
  return self;
}

typedef struct
{
  STCoreDebug *self;
  gchar *host;
  guint16 port;
} DebugThreadArgs;

static gpointer
debug_server_thread (gpointer data)
{
  DebugThreadArgs *args = data;
  STCoreDebug *self = args->self;
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  gchar *guid = NULL;
  gchar *addr = NULL;
  GError *local_error = NULL;

  g_main_context_push_thread_default (priv->listen_context);

  guid = g_dbus_generate_guid ();
  addr = g_strdup_printf ("tcp:host=%s,port=%hu", args->host, args->port);
  LOGI ("debug-server: listening on %s (dedicated thread)", addr);
  LOGD ("debug-server: create GDBusServer at '%s'", addr);

  priv->server =
    g_dbus_server_new_sync (addr,
			    G_DBUS_SERVER_FLAGS_AUTHENTICATION_ALLOW_ANONYMOUS,
			    guid, NULL, NULL, &local_error);
  g_free (guid);
  g_free (addr);

  if (priv->server == NULL)
    {
      g_mutex_lock (&priv->life_mutex);
      priv->thread_start_ok = FALSE;
      priv->thread_start_error = local_error;
      priv->thread_ready = TRUE;
      g_cond_signal (&priv->life_cond);
      g_mutex_unlock (&priv->life_mutex);
      g_main_context_pop_thread_default (priv->listen_context);
      g_free (args->host);
      g_free (args);
      return NULL;
    }

  {
    const gchar *client_addr =
      g_dbus_server_get_client_address (priv->server);
    const gchar *port_key;

    g_clear_pointer (&priv->bind_host, g_free);
    priv->bind_host = g_strdup (args->host);
    priv->bind_port = args->port;

    g_clear_pointer (&priv->client_address, g_free);
    if (client_addr)
      {
	priv->client_address = g_strdup (client_addr);
	port_key = strstr (client_addr, "port=");
	if (port_key != NULL)
	  {
	    unsigned int parsed = 0;

	    if (sscanf (port_key + 5, "%u", &parsed) == 1 && parsed <= 65535)
	      priv->bind_port = (guint16) parsed;
	  }
      }
  }

  g_signal_connect (priv->server, "new-connection",
		    G_CALLBACK (on_new_connection), self);
  g_dbus_server_start (priv->server);

  priv->watchdog_id =
    g_timeout_add (DEBUG_WATCHDOG_INTERVAL_MS, debug_watchdog_cb, self);

  LOGI ("debug-server: ready (%s)",
	priv->client_address ? priv->client_address : "unknown address");

  g_mutex_lock (&priv->life_mutex);
  priv->thread_start_ok = TRUE;
  priv->thread_ready = TRUE;
  g_cond_signal (&priv->life_cond);
  g_mutex_unlock (&priv->life_mutex);

  g_main_loop_run (priv->loop);

  if (priv->watchdog_id)
    {
      g_source_remove (priv->watchdog_id);
      priv->watchdog_id = 0;
    }

  g_mutex_lock (&priv->lock);
  if (priv->connections)
    {
      guint i;

      for (i = 0; i < priv->connections->len; i++)
	g_signal_handlers_disconnect_by_data (priv->connections->pdata[i],
					      self);
      g_ptr_array_set_size (priv->connections, 0);
    }
  g_mutex_unlock (&priv->lock);

  if (priv->server)
    {
      g_dbus_server_stop (priv->server);
      g_clear_object (&priv->server);
      LOGI ("debug-server: stopped");
    }

  g_main_context_pop_thread_default (priv->listen_context);
  g_free (args->host);
  g_free (args);
  return NULL;
}

gboolean
st_core_debug_start (STCoreDebug * self, const gchar * bind_spec,
		     GError ** error)
{
  STCoreDebugPrivate *priv;
  gchar *host = NULL;
  guint16 port = 0;
  const gchar *spec;
  DebugThreadArgs *args;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  if (priv->thread != NULL || priv->server != NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
		   "debug server already started");
      return FALSE;
    }

  spec = (bind_spec && *bind_spec) ? bind_spec : ST_CORE_DEBUG_DEFAULT_BIND;

  if (!parse_bind_spec (spec, &host, &port, error))
    return FALSE;

  g_clear_pointer (&priv->engine_context, g_main_context_unref);
  priv->engine_context = g_main_context_ref_thread_default ();

  g_clear_pointer (&priv->listen_context, g_main_context_unref);
  priv->listen_context = g_main_context_new ();
  g_clear_pointer (&priv->loop, g_main_loop_unref);
  priv->loop = g_main_loop_new (priv->listen_context, FALSE);

  priv->thread_ready = FALSE;
  priv->thread_start_ok = FALSE;
  g_clear_error (&priv->thread_start_error);

  args = g_new0 (DebugThreadArgs, 1);
  args->self = self;
  args->host = host;
  args->port = port;

  priv->thread = g_thread_new ("starter-debug", debug_server_thread, args);

  /* Initial plant snapshot while we still own the engine thread. */
  st_core_debug_sync_plant_counts (self);

  g_mutex_lock (&priv->life_mutex);
  while (!priv->thread_ready)
    g_cond_wait (&priv->life_cond, &priv->life_mutex);
  if (!priv->thread_start_ok)
    {
      if (priv->thread_start_error)
	g_propagate_error (error, priv->thread_start_error);
      else
	g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
		     "debug server failed to start");
      priv->thread_start_error = NULL;
      g_mutex_unlock (&priv->life_mutex);
      g_main_loop_quit (priv->loop);
      g_thread_join (priv->thread);
      priv->thread = NULL;
      g_clear_pointer (&priv->loop, g_main_loop_unref);
      g_clear_pointer (&priv->listen_context, g_main_context_unref);
      g_clear_pointer (&priv->engine_context, g_main_context_unref);
      return FALSE;
    }
  g_mutex_unlock (&priv->life_mutex);

  return TRUE;
}

void
st_core_debug_stop (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;

  if (self == NULL || !ST_IS_CORE_DEBUG (self))
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  if (priv->loop != NULL && g_main_loop_is_running (priv->loop))
    g_main_loop_quit (priv->loop);

  if (priv->thread != NULL)
    {
      g_thread_join (priv->thread);
      priv->thread = NULL;
    }

  g_clear_pointer (&priv->loop, g_main_loop_unref);
  g_clear_pointer (&priv->listen_context, g_main_context_unref);
  g_clear_pointer (&priv->engine_context, g_main_context_unref);
  priv->thread_ready = FALSE;
  priv->thread_start_ok = FALSE;
}

gboolean
st_core_debug_is_active (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  return priv->thread != NULL && priv->thread_start_ok;
}

const gchar *
st_core_debug_get_bind_host (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), NULL);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  return priv->bind_host;
}

guint16
st_core_debug_get_bind_port (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), 0);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  return priv->bind_port;
}

const gchar *
st_core_debug_get_client_address (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), NULL);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  return priv->client_address;
}

void
st_core_debug_emit_peer_changed (STCoreDebug * self, const gchar * name,
				 const gchar * address, guint16 port,
				 guint state, const gchar * event)
{
  STCoreDebugPrivate *priv;
  g_autofree gchar *addr_owned = NULL;
  const gchar *addr;
  const gchar *ev;
  guint16 emit_port = port;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || name == NULL)
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  addr = address ? address : "";
  ev = event ? event : "";

  g_mutex_lock (&priv->lock);
  if (g_strcmp0 (ev, "removed") == 0 || g_strcmp0 (ev, "failed") == 0)
    {
      DebugPeer *existing = g_hash_table_lookup (priv->peers, name);

      if (existing != NULL && (*addr == '\0'))
	{
	  addr_owned = g_strdup (existing->address ? existing->address : "");
	  addr = addr_owned;
	  emit_port = existing->port;
	}
      g_hash_table_remove (priv->peers, name);
    }
  else
    peers_upsert (priv, name, addr, emit_port, state);
  g_mutex_unlock (&priv->lock);

  LOGD ("debug-server PeerChanged %s %s:%u state=%u event=%s", name, addr,
	emit_port, state, ev);

  broadcast_signal (self, "PeerChanged",
		    g_variant_new ("(ssuus)", name, addr, (guint) emit_port,
				   state, ev));
}

void
st_core_debug_emit_input_changed (STCoreDebug * self, STInput * in)
{
  GVariant *item;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || in == NULL)
    return;

  item = g_variant_new ("{s(siddddt)}",
			st_input_get_name (in),
			st_input_get_description (in),
			st_input_get_unit (in),
			st_input_get_min (in),
			st_input_get_max (in),
			st_input_get_step (in),
			st_input_get_val (in), st_input_get_flags (in));

  broadcast_signal (self, "InputChanged", g_variant_new_tuple (&item, 1));
}

void
st_core_debug_emit_output_changed (STCoreDebug * self, STOutput * out)
{
  GVariant *item;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || out == NULL)
    return;

  item = g_variant_new ("{s(siddddt)}",
			st_output_get_name (out),
			st_output_get_description (out),
			st_output_get_unit (out),
			st_output_get_min (out),
			st_output_get_max (out),
			st_output_get_step (out),
			st_output_get_val (out), st_output_get_flags (out));

  broadcast_signal (self, "OutputChanged", g_variant_new_tuple (&item, 1));
}

void
st_core_debug_emit_stats_changed (STCoreDebug * self, STStats * stats)
{
  if (self == NULL || !ST_IS_CORE_DEBUG (self) || stats == NULL)
    return;

  broadcast_signal (self, "StatsChanged",
		    g_variant_new ("(s)", st_stats_get_name (stats)));
}

static void
var_last_value_set (STCoreDebugPrivate * priv, const gchar * name,
		    gdouble value)
{
  gdouble *slot;

  slot = g_hash_table_lookup (priv->var_last_values, name);
  if (slot == NULL)
    {
      slot = g_new (gdouble, 1);
      *slot = value;
      g_hash_table_insert (priv->var_last_values, g_strdup (name), slot);
    }
  else
    *slot = value;
}

static gboolean
var_last_value_changed (STCoreDebugPrivate * priv, const gchar * name,
			gdouble value)
{
  gdouble *slot;

  slot = g_hash_table_lookup (priv->var_last_values, name);
  if (slot == NULL)
    return TRUE;
  return *slot != value;
}

void
st_core_debug_emit_var_changed (STCoreDebug * self, STVar * var)
{
  STCoreDebugPrivate *priv;
  STCore *core;
  g_autoptr (GString) s = NULL;
  const gchar *expr;
  const gchar *name;
  gdouble v = 0;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || var == NULL)
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  core = priv->core;
  name = st_var_get_name (var);
  s = g_string_new ("");
  expr = expr_describe (st_var_get_value (var), s);
  if (core != NULL && core->engine != NULL)
    expr_eval (st_var_get_value (var), core->all_inputs, core->all_outputs,
	       core->engine->variables, &v, NULL);

  g_mutex_lock (&priv->lock);
  var_last_value_set (priv, name, v);
  g_mutex_unlock (&priv->lock);
  LOGD ("debug-server VarChanged %s expr=%s value=%g", name,
	expr ? expr : "", v);
  broadcast_signal (self, "VarChanged",
		    g_variant_new ("(ssd)", name, expr ? expr : "", v));
}

GPtrArray *
st_core_debug_dup_connections (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;
  GPtrArray *out;
  guint i;

  if (self == NULL || !ST_IS_CORE_DEBUG (self))
    return NULL;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  out = g_ptr_array_new_with_free_func (g_object_unref);
  g_mutex_lock (&priv->lock);
  if (priv->connections)
    {
      for (i = 0; i < priv->connections->len; i++)
	{
	  GDBusConnection *conn = priv->connections->pdata[i];

	  if (conn != NULL && !g_dbus_connection_is_closed (conn))
	    g_ptr_array_add (out, g_object_ref (conn));
	}
    }
  g_mutex_unlock (&priv->lock);
  return out;
}

static void
emit_var_changed_to (STCoreDebug * self, GDBusConnection * conn, STVar * var)
{
  STCoreDebugPrivate *priv;
  STCore *core;
  g_autoptr (GString) s = NULL;
  const gchar *expr;
  const gchar *name;
  gdouble v = 0;
  GError *error = NULL;
  GVariant *body;

  if (self == NULL || conn == NULL || var == NULL)
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  core = priv->core;
  name = st_var_get_name (var);
  s = g_string_new ("");
  expr = expr_describe (st_var_get_value (var), s);
  if (core != NULL && core->engine != NULL)
    expr_eval (st_var_get_value (var), core->all_inputs, core->all_outputs,
	       core->engine->variables, &v, NULL);

  g_mutex_lock (&priv->lock);
  var_last_value_set (priv, name, v);
  g_mutex_unlock (&priv->lock);

  body = g_variant_ref_sink (g_variant_new ("(ssd)", name,
					    expr ? expr : "", v));
  g_dbus_connection_emit_signal (conn, NULL, ST_CORE_DEBUG_OBJECT_PATH,
				 ST_CORE_DEBUG_INTERFACE, "VarChanged", body,
				 &error);
  g_variant_unref (body);
  if (error)
    {
      LOGW ("debug-server VarChanged to client failed: %s", error->message);
      g_error_free (error);
    }
}

void
st_core_debug_emit_vars_depending_on_to (STCoreDebug * self,
					 GDBusConnection * conn,
					 const gchar * id)
{
  STCoreDebugPrivate *priv;
  STCore *core;
  GHashTableIter iter;
  gpointer key, value;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || conn == NULL || id == NULL
      || *id == '\0')
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  core = priv->core;
  if (core == NULL || core->engine == NULL || core->engine->variables == NULL)
    return;

  g_hash_table_iter_init (&iter, core->engine->variables);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      STVar *var = value;
      gdouble v = 0;

      if (!expr_have_ref_to
	  (st_var_get_value (var), id, core->engine->variables))
	continue;
      if (!expr_eval
	  (st_var_get_value (var), core->all_inputs, core->all_outputs,
	   core->engine->variables, &v, NULL))
	continue;
      g_mutex_lock (&priv->lock);
      {
	gboolean changed =
	  var_last_value_changed (priv, st_var_get_name (var), v);
	g_mutex_unlock (&priv->lock);
	if (!changed)
	  continue;
      }
      emit_var_changed_to (self, conn, var);
    }
}

void
st_core_debug_emit_vars_depending_on (STCoreDebug * self, const gchar * id)
{
  STCoreDebugPrivate *priv;
  STCore *core;
  GHashTableIter iter;
  gpointer key, value;

  if (self == NULL || !ST_IS_CORE_DEBUG (self) || id == NULL || *id == '\0')
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  core = priv->core;
  if (core == NULL || core->engine == NULL || core->engine->variables == NULL)
    return;

  g_hash_table_iter_init (&iter, core->engine->variables);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      STVar *var = value;
      gdouble v = 0;

      if (!expr_have_ref_to
	  (st_var_get_value (var), id, core->engine->variables))
	continue;
      if (!expr_eval
	  (st_var_get_value (var), core->all_inputs, core->all_outputs,
	   core->engine->variables, &v, NULL))
	continue;
      g_mutex_lock (&priv->lock);
      {
	gboolean changed =
	  var_last_value_changed (priv, st_var_get_name (var), v);
	g_mutex_unlock (&priv->lock);
	if (!changed)
	  continue;
      }
      st_core_debug_emit_var_changed (self, var);
    }
}

void
st_core_debug_emit_rule_triggered (STCoreDebug * self, const gchar * dest,
				   const gchar * describe)
{
  if (self == NULL || !ST_IS_CORE_DEBUG (self) || dest == NULL)
    return;

  broadcast_signal (self, "RuleTriggered",
		    g_variant_new ("(ss)", dest, describe ? describe : ""));
}

void
st_core_debug_emit_trigger_triggered (STCoreDebug * self, const gchar * dest,
				      const gchar * describe)
{
  if (self == NULL || !ST_IS_CORE_DEBUG (self) || dest == NULL)
    return;

  broadcast_signal (self, "TriggerTriggered",
		    g_variant_new ("(ss)", dest, describe ? describe : ""));
}

static STInput *
lookup_input (STCore * core, const gchar * id)
{
  ClientInputMap *map;
  const GPtrArray *inputs;

  if (core == NULL || core->all_inputs == NULL || id == NULL)
    return NULL;

  map = g_hash_table_lookup (core->all_inputs, id);
  if (map == NULL || map->client == NULL)
    return NULL;

  inputs = st_client_get_inputs (map->client);
  if (inputs == NULL || map->index >= inputs->len)
    return NULL;

  return inputs->pdata[map->index];
}

static STOutput *
lookup_output (STCore * core, const gchar * id)
{
  ClientOutputMap *map;
  const GPtrArray *outputs;

  if (core == NULL || core->all_outputs == NULL || id == NULL)
    return NULL;

  map = g_hash_table_lookup (core->all_outputs, id);
  if (map == NULL || map->client == NULL)
    return NULL;

  outputs = st_client_get_outputs (map->client);
  if (outputs == NULL || map->index >= outputs->len)
    return NULL;

  return outputs->pdata[map->index];
}

gboolean
st_core_debug_set_input (STCoreDebug * self, const gchar * id, gdouble value,
			 guint64 flags, GError ** error)
{
  STCoreDebugPrivate *priv;
  STInput *in;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);
  g_return_val_if_fail (id != NULL, FALSE);

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  in = lookup_input (priv->core, id);
  if (in == NULL)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_UNDEFINED_IDENTIFIER,
		   "unknown input '%s'", id);
      return FALSE;
    }

  if (!st_input_set_val (in, value, error))
    return FALSE;
  if (!st_input_set_flags (in, flags, error))
    return FALSE;

  /*
   * Local set_val does not go through STClient "input-changed". Drive the
   * same engine path as peer updates so watchpoints / rules / history run.
   * SetInput is already marshaled onto engine_context when needed.
   */
  st_core_handle_input_changed (priv->core, in);

  LOGI ("debug-server SetInput %s = %g flags=%" G_GUINT64_FORMAT, id, value,
	flags);
  return TRUE;
}

gboolean
st_core_debug_set_output (STCoreDebug * self, const gchar * id, gdouble value,
			  guint64 flags, GError ** error)
{
  STCoreDebugPrivate *priv;
  ClientOutputMap *map;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);
  g_return_val_if_fail (id != NULL, FALSE);

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  if (priv->core == NULL || priv->core->all_outputs == NULL)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_UNDEFINED_IDENTIFIER,
		   "unknown output '%s'", id);
      return FALSE;
    }

  map = g_hash_table_lookup (priv->core->all_outputs, id);
  if (map == NULL || map->client == NULL)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_UNDEFINED_IDENTIFIER,
		   "unknown output '%s'", id);
      return FALSE;
    }

  /* Debugger force: always call through, ignore MANUAL_OVERRIDE gating. */
  if (!st_client_set_output (map->client, id, value, flags))
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "SetOutput failed for '%s'", id);
      return FALSE;
    }

  LOGI ("debug-server SetOutput %s = %g flags=%" G_GUINT64_FORMAT, id, value,
	flags);
  return TRUE;
}

static guint
add_point (GHashTable * table, guint * next_handle, const gchar * id,
	   GError ** error)
{
  DebugPoint *point;
  guint handle;

  if (id == NULL || *id == '\0')
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		   "empty breakpoint/watchpoint id");
      return 0;
    }

  handle = (*next_handle)++;
  if (handle == 0)
    handle = (*next_handle)++;

  point = g_new0 (DebugPoint, 1);
  point->handle = handle;
  point->id = g_strdup (id);
  g_hash_table_insert (table, GUINT_TO_POINTER (handle), point);
  return handle;
}

static gboolean
remove_point (GHashTable * table, guint handle, GError ** error)
{
  if (handle == 0 || !g_hash_table_remove (table, GUINT_TO_POINTER (handle)))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		   "unknown handle %u", handle);
      return FALSE;
    }
  return TRUE;
}

static DebugPoint *
find_point_by_id (GHashTable * table, const gchar * id)
{
  GHashTableIter iter;
  gpointer key, value;

  if (id == NULL)
    return NULL;

  g_hash_table_iter_init (&iter, table);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      DebugPoint *point = value;

      if (g_strcmp0 (point->id, id) == 0)
	return point;
    }
  return NULL;
}

static void
enter_stopped (STCoreDebug * self, const gchar * reason, const gchar * id,
	       gdouble value, guint handle)
{
  STCoreDebugPrivate *priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  gchar *stop_id_copy;

  g_mutex_lock (&priv->lock);
  priv->paused = TRUE;
  g_free (priv->stop_reason);
  g_free (priv->stop_id);
  priv->stop_reason = g_strdup (reason);
  priv->stop_id = g_strdup (id ? id : "");
  priv->stop_value = value;
  priv->stop_handle = handle;
  stop_id_copy = g_strdup (priv->stop_id);
  g_mutex_unlock (&priv->lock);

  LOGI ("debug-server Stopped reason=%s id=%s value=%g handle=%u", reason,
	stop_id_copy, value, handle);

  broadcast_signal (self, "Stopped",
		    g_variant_new ("(ssdu)", reason, stop_id_copy, value,
				   handle));
  g_free (stop_id_copy);
}

guint
st_core_debug_add_breakpoint (STCoreDebug * self, const gchar * id,
			      GError ** error)
{
  STCoreDebugPrivate *priv;
  guint handle;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), 0);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  handle = add_point (priv->breakpoints, &priv->next_handle, id, error);
  g_mutex_unlock (&priv->lock);
  return handle;
}

gboolean
st_core_debug_remove_breakpoint (STCoreDebug * self, guint handle,
				 GError ** error)
{
  STCoreDebugPrivate *priv;
  gboolean ok;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  ok = remove_point (priv->breakpoints, handle, error);
  g_mutex_unlock (&priv->lock);
  return ok;
}

guint
st_core_debug_add_watchpoint (STCoreDebug * self, const gchar * id,
			      GError ** error)
{
  STCoreDebugPrivate *priv;
  guint handle;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), 0);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  handle = add_point (priv->watchpoints, &priv->next_handle, id, error);
  g_mutex_unlock (&priv->lock);
  return handle;
}

gboolean
st_core_debug_remove_watchpoint (STCoreDebug * self, guint handle,
				 GError ** error)
{
  STCoreDebugPrivate *priv;
  gboolean ok;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  ok = remove_point (priv->watchpoints, handle, error);
  g_mutex_unlock (&priv->lock);
  return ok;
}

void
st_core_debug_continue (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;
  gchar *was_reason = NULL;
  gchar *was_id = NULL;

  if (self == NULL || !ST_IS_CORE_DEBUG (self))
    return;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  if (!priv->paused)
    {
      g_mutex_unlock (&priv->lock);
      return;
    }

  was_reason = g_strdup (priv->stop_reason ? priv->stop_reason : "");
  was_id = g_strdup (priv->stop_id ? priv->stop_id : "");
  priv->paused = FALSE;
  g_clear_pointer (&priv->stop_reason, g_free);
  g_clear_pointer (&priv->stop_id, g_free);
  priv->stop_value = 0;
  priv->stop_handle = 0;
  g_mutex_unlock (&priv->lock);

  LOGI ("debug-server Continue (was stopped: %s %s)", was_reason, was_id);
  g_free (was_reason);
  g_free (was_id);
}

gboolean
st_core_debug_is_paused (STCoreDebug * self)
{
  STCoreDebugPrivate *priv;
  gboolean paused;

  g_return_val_if_fail (ST_IS_CORE_DEBUG (self), FALSE);
  priv = ST_CORE_DEBUG_GET_PRIVATE (self);
  g_mutex_lock (&priv->lock);
  paused = priv->paused;
  g_mutex_unlock (&priv->lock);
  return paused;
}

gboolean
st_core_debug_intercept_change (STCoreDebug * self, const gchar * id,
				gdouble value)
{
  STCoreDebugPrivate *priv;
  guint watch_handle = 0;
  guint brk_handle = 0;
  gboolean hit_watch = FALSE;
  gboolean hit_brk = FALSE;

  if (self == NULL || !ST_IS_CORE_DEBUG (self))
    return FALSE;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  g_mutex_lock (&priv->lock);
  if (priv->paused)
    {
      g_mutex_unlock (&priv->lock);
      return TRUE;
    }

  {
    DebugPoint *watch = find_point_by_id (priv->watchpoints, id);
    DebugPoint *brk = find_point_by_id (priv->breakpoints, id);

    if (watch != NULL)
      {
	hit_watch = TRUE;
	watch_handle = watch->handle;
      }
    else if (brk != NULL)
      {
	hit_brk = TRUE;
	brk_handle = brk->handle;
      }
  }
  g_mutex_unlock (&priv->lock);

  if (hit_watch)
    {
      enter_stopped (self, "watchpoint", id, value, watch_handle);
      return TRUE;
    }
  if (hit_brk)
    {
      enter_stopped (self, "breakpoint", id, value, brk_handle);
      return TRUE;
    }

  return FALSE;
}

gboolean
st_core_debug_intercept_apply (STCoreDebug * self, const gchar * id)
{
  STCoreDebugPrivate *priv;
  guint brk_handle = 0;
  gboolean hit = FALSE;

  if (self == NULL || !ST_IS_CORE_DEBUG (self))
    return FALSE;

  priv = ST_CORE_DEBUG_GET_PRIVATE (self);

  g_mutex_lock (&priv->lock);
  if (priv->paused)
    {
      g_mutex_unlock (&priv->lock);
      return TRUE;
    }

  /* id == NULL means full re-eval (peer ready); only honor pause. */
  if (id == NULL)
    {
      g_mutex_unlock (&priv->lock);
      return FALSE;
    }

  {
    DebugPoint *brk = find_point_by_id (priv->breakpoints, id);

    if (brk != NULL)
      {
	hit = TRUE;
	brk_handle = brk->handle;
      }
  }
  g_mutex_unlock (&priv->lock);

  if (hit)
    {
      enter_stopped (self, "breakpoint", id, 0, brk_handle);
      return TRUE;
    }

  return FALSE;
}
