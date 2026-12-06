/*
 * libstarter-core - server.c
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <https://www.gnu.org/licenses/>.
 */

#include <string.h>
#include <stdio.h>

#include <gio/gio.h>

#include <starter/stats.h>
#include <starter/process-stats-collector.h>
#include <starter/server.h>
#include <starter/service-dbus.h>
#include <starter/input.h>
#include <starter/output.h>

#include "starter-service-generated.h"
#include "internals.h"

typedef struct
{
  GDBusConnection *conn;
  StService *skel;
  guint peer_id;
  gboolean authenticated;
  gchar *info;
} PeerEntry;

typedef struct
{
  STStatsCollector *stats_coll;
  GDBusServer *server;
  GPtrArray *peers;
  gchar *name;
  guint port;
  STVersion version;
  GPtrArray *inputs;
  GPtrArray *outputs;
  STStats *stats;

  GMainContext *listen_context;
  gboolean running;
  gboolean disposing;
  GRecMutex lock;

  gchar *auth_token;
  guchar *auth_digest;
  gsize auth_digest_len;
  gboolean auth_open;

  gchar *bind_address;
  guint next_peer_id;

  guint stats_changed_sid;
} STServerPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (STServer, st_server, G_TYPE_OBJECT)
#define ST_SERVER_GET_PRIVATE(obj) \
  ((STServerPrivate *) st_server_get_instance_private (ST_SERVER (obj)))
#define ST_SERVER_PEER_QUARK g_quark_from_static_string ("st-server-peer")
     enum
     {
       SIGNAL_CLIENT_CONNECTED,
       SIGNAL_CLIENT_DISCONNECTED,
       SIGNAL_CLIENT_DROPPED,
       SIGNAL_CLIENT_AUTHENTICATED,
       SIGNAL_PEER_COUNT_CHANGED,
       SIGNAL_IO_LIST_CHANGED,
       N_SIGNALS
     };

     static guint st_server_signals[N_SIGNALS];

     static void
       server_emit_peer_io_list_dbus (GDBusConnection * conn,
				      gboolean inputs_changed,
				      gboolean outputs_changed)
{
  GVariant *body;

  body = g_variant_ref_sink (g_variant_new ("(bb)", inputs_changed,
					    outputs_changed));
  g_dbus_connection_emit_signal (conn, NULL, ST_SERVICE_DBUS_PATH,
				 "org.starter.Service", "IoListChanged", body,
				 NULL);
  g_variant_unref (body);
}

void
st_server_peer_free (STServerPeer * peer)
{
  if (peer == NULL)
    return;
  g_free (peer->info);
  g_free (peer);
}

static gpointer
copy_st_input (gconstpointer src, gpointer user_data)
{
  (void) user_data;
  return st_input_dup (src);
}

static gpointer
copy_st_output (gconstpointer src, gpointer user_data)
{
  (void) user_data;
  return st_output_dup (src);
}

static gboolean
digest_equals (const guchar * a, const guchar * b, gsize len)
{
  guchar acc = 0;
  gsize i;

  for (i = 0; i < len; i++)
    acc |= (guchar) (a[i] ^ b[i]);
  return acc == 0;
}

static void
server_update_auth_digest (STServerPrivate * priv)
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
server_token_digest_ok (STServerPrivate * priv, const gchar * token)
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

  return digest_equals (digest, priv->auth_digest, digest_len);
}

typedef struct
{
  STServer *self;
  guint signal_id;
  guint peer_id;
  gchar *text;
  gboolean flag;
  gboolean inputs_changed;
  gboolean outputs_changed;
} EmitSignalJob;

static gboolean
server_emit_signal_idle (gpointer data)
{
  EmitSignalJob *job = data;
  STServer *self = job->self;

  switch (job->signal_id)
    {
    case SIGNAL_CLIENT_CONNECTED:
      g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_CONNECTED], 0,
		     job->peer_id, job->text != NULL ? job->text : "");
      break;
    case SIGNAL_CLIENT_DISCONNECTED:
      g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_DISCONNECTED], 0,
		     job->peer_id, job->flag);
      break;
    case SIGNAL_CLIENT_DROPPED:
      g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_DROPPED], 0,
		     job->peer_id, job->text != NULL ? job->text : "");
      break;
    case SIGNAL_CLIENT_AUTHENTICATED:
      g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_AUTHENTICATED], 0,
		     job->peer_id);
      break;
    case SIGNAL_PEER_COUNT_CHANGED:
      g_signal_emit (self, st_server_signals[SIGNAL_PEER_COUNT_CHANGED], 0,
		     job->peer_id);
      break;
    case SIGNAL_IO_LIST_CHANGED:
      g_signal_emit (self, st_server_signals[SIGNAL_IO_LIST_CHANGED], 0,
		     job->inputs_changed, job->outputs_changed);
      break;
    default:
      break;
    }

  g_object_unref (job->self);
  g_free (job->text);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static void
server_emit_gobject_signal (STServer * self, guint signal_id, guint peer_id,
			    const gchar * text, gboolean flag,
			    gboolean inputs_changed, gboolean outputs_changed)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  EmitSignalJob *job;

  /* finalize has begun — never g_object_ref / idle-marshal. */
  if (priv->disposing || priv->listen_context == NULL)
    return;

  if (signal_id == SIGNAL_CLIENT_CONNECTED
      || signal_id == SIGNAL_CLIENT_DROPPED)
    {
      if (g_main_context_is_owner (priv->listen_context))
	{
	  switch (signal_id)
	    {
	    case SIGNAL_CLIENT_CONNECTED:
	      g_signal_emit (self,
			     st_server_signals[SIGNAL_CLIENT_CONNECTED], 0,
			     peer_id, text != NULL ? text : "");
	      return;
	    case SIGNAL_CLIENT_DROPPED:
	      g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_DROPPED],
			     0, peer_id, text != NULL ? text : "");
	      return;
	    default:
	      break;
	    }
	}
    }
  else if (g_main_context_is_owner (priv->listen_context))
    {
      switch (signal_id)
	{
	case SIGNAL_CLIENT_DISCONNECTED:
	  g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_DISCONNECTED],
			 0, peer_id, flag);
	  return;
	case SIGNAL_CLIENT_AUTHENTICATED:
	  g_signal_emit (self, st_server_signals[SIGNAL_CLIENT_AUTHENTICATED],
			 0, peer_id);
	  return;
	case SIGNAL_PEER_COUNT_CHANGED:
	  g_signal_emit (self, st_server_signals[SIGNAL_PEER_COUNT_CHANGED],
			 0, peer_id);
	  return;
	case SIGNAL_IO_LIST_CHANGED:
	  g_signal_emit (self, st_server_signals[SIGNAL_IO_LIST_CHANGED], 0,
			 inputs_changed, outputs_changed);
	  return;
	default:
	  break;
	}
    }

  job = g_new0 (EmitSignalJob, 1);
  job->self = g_object_ref (self);
  job->signal_id = signal_id;
  job->peer_id = peer_id;
  job->text = text != NULL ? g_strdup (text) : NULL;
  job->flag = flag;
  job->inputs_changed = inputs_changed;
  job->outputs_changed = outputs_changed;
  g_main_context_invoke (priv->listen_context, server_emit_signal_idle, job);
}

static PeerEntry *
server_find_peer_by_id (STServerPrivate * priv, guint peer_id)
{
  guint i;

  for (i = 0; i < priv->peers->len; i++)
    {
      PeerEntry *peer = priv->peers->pdata[i];

      if (peer != NULL && peer->peer_id == peer_id)
	return peer;
    }
  return NULL;
}

static PeerEntry *
server_find_peer_by_conn (STServerPrivate * priv, GDBusConnection * conn)
{
  guint i;

  if (conn == NULL)
    return NULL;

  for (i = 0; i < priv->peers->len; i++)
    {
      PeerEntry *peer = priv->peers->pdata[i];

      if (peer != NULL && peer->conn == conn)
	return peer;
    }
  return NULL;
}

static PeerEntry *
server_peer_from_skeleton (StService * skel)
{
  return g_object_get_qdata (G_OBJECT (skel), ST_SERVER_PEER_QUARK);
}

/*
 * GDBus may report is_closed while the TCP fd is still in CLOSE-WAIT.
 * Force a full duplex shutdown + close so peers do not stick (parity with
 * starter-core debug-server).
 */
static void
server_force_tcp_shutdown (GDBusConnection * conn)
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

  g_socket_shutdown (sock, TRUE, TRUE, NULL);
  g_socket_close (sock, NULL);
}

static void
peer_entry_free (PeerEntry * peer)
{
  if (peer == NULL)
    return;

  if (peer->skel != NULL)
    {
      g_object_set_qdata (G_OBJECT (peer->skel), ST_SERVER_PEER_QUARK, NULL);
      if (G_IS_DBUS_INTERFACE_SKELETON (peer->skel))
	g_dbus_interface_skeleton_unexport (G_DBUS_INTERFACE_SKELETON
					    (peer->skel));
      /* Drops handle-* handlers with the skeleton. */
      g_clear_object (&peer->skel);
    }

  if (peer->conn != NULL)
    {
      g_object_set_data (G_OBJECT (peer->conn), "st-server-self", NULL);
      g_signal_handlers_disconnect_by_data (peer->conn, peer);
      if (!g_dbus_connection_is_closed (peer->conn))
	g_dbus_connection_close (peer->conn, NULL, NULL, NULL);
      server_force_tcp_shutdown (peer->conn);
      g_clear_object (&peer->conn);
    }

  g_free (peer->info);
  g_free (peer);
}

static void
peer_entry_array_free (gpointer data)
{
  peer_entry_free (data);
}

static gboolean
peer_require_authenticated (STServerPrivate * priv, PeerEntry * peer,
			    GDBusMethodInvocation * invocation)
{
  if (priv->auth_open || (peer != NULL && peer->authenticated))
    return TRUE;

  g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
					 G_DBUS_ERROR_ACCESS_DENIED,
					 "authentication required");
  return FALSE;
}

static GVariant *
server_build_inputs_variant (const GPtrArray * inputs)
{
  GVariantBuilder builder;
  guint i;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{s(siddddt)}"));
  if (inputs != NULL)
    {
      for (i = 0; i < inputs->len; i++)
	{
	  const STInput *in = inputs->pdata[i];

	  g_variant_builder_add (&builder, "{s(siddddt)}",
				 st_input_get_name (in),
				 st_input_get_description (in),
				 st_input_get_unit (in),
				 st_input_get_min (in),
				 st_input_get_max (in),
				 st_input_get_step (in),
				 st_input_get_val (in),
				 st_input_get_flags (in));
	}
    }
  return g_variant_builder_end (&builder);
}

static GVariant *
server_build_outputs_variant (const GPtrArray * outputs)
{
  GVariantBuilder builder;
  guint i;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{s(siddddt)}"));
  if (outputs != NULL)
    {
      for (i = 0; i < outputs->len; i++)
	{
	  const STOutput *out = outputs->pdata[i];

	  g_variant_builder_add (&builder, "{s(siddddt)}",
				 st_output_get_name (out),
				 st_output_get_description (out),
				 st_output_get_unit (out),
				 st_output_get_min (out),
				 st_output_get_max (out),
				 st_output_get_step (out),
				 st_output_get_val (out),
				 st_output_get_flags (out));
	}
    }
  return g_variant_builder_end (&builder);
}

static GVariant *
server_build_stats_variant (STStats * stats)
{
  const gchar *name;
  STStatsEntry vmsize;
  STStatsEntry vmrss;
  STStatsEntry vmswap;
  STStatsEntry io_read;
  STStatsEntry io_write;
  STStatsEntry priority;
  STStatsEntry threads;
  STStatsEntry icswitch;
  STStatsEntry cpu;

  st_stats_get_full (stats, &name, &vmsize, &vmrss, &vmswap, &io_read,
		     &io_write, &priority, &threads, &icswitch, &cpu);

  return g_variant_new ("(sddddddddddddddddddddddddddd)",
			name,
			vmsize.min, vmsize.max, vmsize.last,
			vmrss.min, vmrss.max, vmrss.last,
			vmswap.min, vmswap.max, vmswap.last,
			io_read.min, io_read.max, io_read.last,
			io_write.min, io_write.max, io_write.last,
			priority.min, priority.max, priority.last,
			threads.min, threads.max, threads.last,
			icswitch.min, icswitch.max, icswitch.last,
			cpu.min, cpu.max, cpu.last);
}

static GVariant *
server_build_input_changed_variant (STInput * input)
{
  GVariant *item;

  item = g_variant_new ("{s(siddddt)}",
			st_input_get_name (input),
			st_input_get_description (input),
			st_input_get_unit (input),
			st_input_get_min (input),
			st_input_get_max (input),
			st_input_get_step (input),
			st_input_get_val (input), st_input_get_flags (input));
  return item;
}

static GVariant *
server_build_output_changed_variant (STOutput * output)
{
  GVariant *item;

  item = g_variant_new ("{s(siddddt)}",
			st_output_get_name (output),
			st_output_get_description (output),
			st_output_get_unit (output),
			st_output_get_min (output),
			st_output_get_max (output),
			st_output_get_step (output),
			st_output_get_val (output),
			st_output_get_flags (output));
  return item;
}

/* Caller holds @priv->lock. Removes @peer without running the free-func. */
static PeerEntry *
server_steal_peer_unlocked (STServerPrivate * priv, PeerEntry * peer)
{
  if (peer == NULL)
    return NULL;

  g_ptr_array_set_free_func (priv->peers, NULL);
  g_ptr_array_remove (priv->peers, peer);
  g_ptr_array_set_free_func (priv->peers, peer_entry_array_free);
  return peer;
}

/*
 * Caller holds @priv->lock. Steals the peer, unlocks, tears down GDBus objects,
 * then re-locks so callers can keep iterating under the same lock discipline.
 */
static void
server_drop_peer_entry (STServer * self, PeerEntry * peer,
			const gchar * reason, gboolean emit_dropped)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  guint peer_id;
  guint n_peers;

  if (peer == NULL)
    return;

  peer_id = peer->peer_id;
  server_steal_peer_unlocked (priv, peer);
  n_peers = priv->peers->len;
  g_rec_mutex_unlock (&priv->lock);

  if (emit_dropped && reason != NULL)
    server_emit_gobject_signal (self, SIGNAL_CLIENT_DROPPED, peer_id, reason,
				FALSE, FALSE, FALSE);

  peer_entry_free (peer);
  server_emit_gobject_signal (self, SIGNAL_PEER_COUNT_CHANGED, n_peers,
			      NULL, FALSE, FALSE, FALSE);

  g_rec_mutex_lock (&priv->lock);
}

static gboolean
on_handle_authenticate (StService * iface, GDBusMethodInvocation * invocation,
			const gchar * arg_token, gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  gboolean ok;

  g_rec_mutex_lock (&priv->lock);
  if (peer == NULL)
    {
      g_rec_mutex_unlock (&priv->lock);
      g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
					     G_DBUS_ERROR_FAILED, "no peer");
      return TRUE;
    }

  if (priv->auth_open)
    ok = TRUE;
  else if (peer->authenticated)
    ok = TRUE;
  else
    ok = server_token_digest_ok (priv, arg_token);

  if (ok && !priv->auth_open)
    peer->authenticated = TRUE;

  st_service_complete_authenticate (iface, invocation, ok);
  g_rec_mutex_unlock (&priv->lock);

  if (ok && !priv->auth_open)
    server_emit_gobject_signal (self, SIGNAL_CLIENT_AUTHENTICATED,
				peer->peer_id, NULL, FALSE, FALSE, FALSE);
  else if (!ok)
    {
      g_rec_mutex_lock (&priv->lock);
      if (server_find_peer_by_conn (priv, peer->conn) == peer)
	server_drop_peer_entry (self, peer, "auth-failed", TRUE);
      g_rec_mutex_unlock (&priv->lock);
    }

  return TRUE;
}

static gboolean
on_handle_get_name (StService * iface, GDBusMethodInvocation * invocation,
		    gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  gchar *name;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }
  name = g_strdup (priv->name);
  st_service_complete_get_name (iface, invocation, name);
  g_free (name);
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
on_handle_get_version (StService * iface, GDBusMethodInvocation * invocation,
		       gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  GVariant *version;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }
  version = g_variant_new ("(iii)", priv->version.major, priv->version.minor,
			   priv->version.micro);
  st_service_complete_get_version (iface, invocation, version);
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
on_handle_get_inputs (StService * iface, GDBusMethodInvocation * invocation,
		      gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  GVariant *inputs;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }
  inputs = server_build_inputs_variant (priv->inputs);
  st_service_complete_get_inputs (iface, invocation, inputs);
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
on_handle_get_outputs (StService * iface, GDBusMethodInvocation * invocation,
		       gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  GVariant *outputs;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }
  outputs = server_build_outputs_variant (priv->outputs);
  st_service_complete_get_outputs (iface, invocation, outputs);
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
on_handle_set_output (StService * iface, GDBusMethodInvocation * invocation,
		      const gchar * arg_id, gdouble arg_value,
		      guint64 arg_flags, gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  GError *error = NULL;
  guint i;
  gboolean res = FALSE;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }

  if (priv->outputs != NULL)
    {
      for (i = 0; i < priv->outputs->len && !res; i++)
	{
	  STOutput *out = priv->outputs->pdata[i];
	  gchar *name = st_output_dup_name (out);

	  if (name != NULL && strcmp (arg_id, name) == 0)
	    {
	      res = st_output_set_val (out, arg_value, &error)
		&& st_output_set_flags (out, arg_flags, &error);
	    }
	  g_free (name);
	}
    }

  st_service_complete_set_output (iface, invocation, res ? 1 : 0);
  if (error != NULL)
    {
      LOGD ("SetOutput error: %s", error->message);
      g_error_free (error);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
on_handle_set_input (StService * iface, GDBusMethodInvocation * invocation,
		     const gchar * arg_id, gdouble arg_value,
		     guint64 arg_flags, gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  GError *error = NULL;
  guint i;
  gboolean res = FALSE;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }

  if (priv->inputs != NULL)
    {
      for (i = 0; i < priv->inputs->len && !res; i++)
	{
	  STInput *in = priv->inputs->pdata[i];
	  gchar *name = st_input_dup_name (in);

	  if (name != NULL && strcmp (arg_id, name) == 0)
	    {
	      res = st_input_set_val (in, arg_value, &error)
		&& st_input_set_flags (in, arg_flags, &error);
	    }
	  g_free (name);
	}
    }

  st_service_complete_set_input (iface, invocation, res ? 1 : 0);
  if (error != NULL)
    {
      LOGD ("SetInput error: %s", error->message);
      g_error_free (error);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
on_handle_get_stats (StService * iface, GDBusMethodInvocation * invocation,
		     gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer = server_peer_from_skeleton (iface);
  GVariant *stats;

  g_rec_mutex_lock (&priv->lock);
  if (!peer_require_authenticated (priv, peer, invocation))
    {
      g_rec_mutex_unlock (&priv->lock);
      return TRUE;
    }
  stats = server_build_stats_variant (priv->stats);
  st_service_complete_get_stats (iface, invocation, stats);
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static void
server_connect_skeleton_handlers (STServer * self, PeerEntry * peer)
{
  StService *skel = peer->skel;

  g_object_set_qdata (G_OBJECT (skel), ST_SERVER_PEER_QUARK, peer);
  g_signal_connect (skel, "handle-authenticate",
		    G_CALLBACK (on_handle_authenticate), self);
  g_signal_connect (skel, "handle-get-name",
		    G_CALLBACK (on_handle_get_name), self);
  g_signal_connect (skel, "handle-get-version",
		    G_CALLBACK (on_handle_get_version), self);
  g_signal_connect (skel, "handle-get-inputs",
		    G_CALLBACK (on_handle_get_inputs), self);
  g_signal_connect (skel, "handle-get-outputs",
		    G_CALLBACK (on_handle_get_outputs), self);
  g_signal_connect (skel, "handle-set-output",
		    G_CALLBACK (on_handle_set_output), self);
  g_signal_connect (skel, "handle-set-input",
		    G_CALLBACK (on_handle_set_input), self);
  g_signal_connect (skel, "handle-get-stats",
		    G_CALLBACK (on_handle_get_stats), self);
}

static void
connection_closed (GDBusConnection * connection,
		   gboolean remote_peer_vanished, GError * error,
		   gpointer user_data)
{
  PeerEntry *peer = user_data;
  STServer *self;
  STServerPrivate *priv;

  (void) error;

  if (peer == NULL)
    return;

  self = g_object_get_data (G_OBJECT (connection), "st-server-self");
  if (self == NULL)
    return;

  priv = ST_SERVER_GET_PRIVATE (self);

  /* Reclaim TCP immediately; drop path also force-closes in peer_entry_free. */
  if (!g_dbus_connection_is_closed (connection))
    g_dbus_connection_close (connection, NULL, NULL, NULL);
  server_force_tcp_shutdown (connection);

  g_rec_mutex_lock (&priv->lock);
  if (server_find_peer_by_conn (priv, connection) != peer)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }

  server_emit_gobject_signal (self, SIGNAL_CLIENT_DISCONNECTED,
			      peer->peer_id, NULL, remote_peer_vanished,
			      FALSE, FALSE);
  server_drop_peer_entry (self, peer, NULL, FALSE);
  g_rec_mutex_unlock (&priv->lock);
}

static gboolean
server_export_peer (STServer * self, PeerEntry * peer, GError ** error)
{
  gboolean ok;

  ok =
    g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (peer->skel),
				      peer->conn, ST_SERVICE_DBUS_PATH,
				      error);
  if (!ok)
    {
      LOGI ("STServer: export failed peer %u: %s", peer->peer_id,
	    error != NULL && *error != NULL ? (*error)->message : "?");
      return FALSE;
    }
  return TRUE;
}

static void
server_broadcast_io_list_changed (STServer * self, gboolean inputs_changed,
				  gboolean outputs_changed)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  GPtrArray *connections;
  gint i;
  guint n;

  /*
   * Emit D-Bus IoListChanged without holding @priv->lock: clients refresh via
   * GetInputs and the method handler needs the same mutex.
   *
   * Use a direct connection emit: the skeleton g_signal_emit_by_name path does
   * not always reach peers (boolean IoListChanged vs variant signals).
   */
  connections = g_ptr_array_new_with_free_func (g_object_unref);
  g_rec_mutex_lock (&priv->lock);
  for (i = (gint) priv->peers->len - 1; i >= 0; i--)
    {
      PeerEntry *peer = priv->peers->pdata[i];

      if (peer == NULL || peer->skel == NULL)
	continue;
      if (!priv->auth_open && !peer->authenticated)
	continue;
      if (g_dbus_connection_is_closed (peer->conn))
	{
	  server_drop_peer_entry (self, peer, "already closed", TRUE);
	  continue;
	}
      g_ptr_array_add (connections, g_object_ref (peer->conn));
    }
  g_rec_mutex_unlock (&priv->lock);

  for (n = 0; n < connections->len; n++)
    server_emit_peer_io_list_dbus (connections->pdata[n], inputs_changed,
				   outputs_changed);
  g_ptr_array_unref (connections);

  server_emit_gobject_signal (self, SIGNAL_IO_LIST_CHANGED, 0, NULL, FALSE,
			      inputs_changed, outputs_changed);
}

typedef struct
{
  STServer *self;
  STInput *input;
  STOutput *output;
  STStats *stats;
} BroadcastJob;

static void
server_broadcast_input_on_listen (STServer * self, STInput * input)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  GVariant *item;
  gint i;

  /*
   * Codegen emit sinks floating args into the D-Bus tuple. Sink once here so
   * multi-peer emits (and our final unref) share a stable non-floating ref.
   */
  item = g_variant_ref_sink (server_build_input_changed_variant (input));
  g_rec_mutex_lock (&priv->lock);
  for (i = (gint) priv->peers->len - 1; i >= 0; i--)
    {
      PeerEntry *peer = priv->peers->pdata[i];

      if (peer == NULL || peer->skel == NULL)
	continue;
      if (!priv->auth_open && !peer->authenticated)
	continue;
      if (g_dbus_connection_is_closed (peer->conn))
	{
	  server_drop_peer_entry (self, peer, "already closed", TRUE);
	  continue;
	}
      st_service_emit_input_changed (peer->skel, item);
    }
  g_rec_mutex_unlock (&priv->lock);
  g_variant_unref (item);
}

static void
server_broadcast_output_on_listen (STServer * self, STOutput * output)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  GVariant *item;
  gint i;

  item = g_variant_ref_sink (server_build_output_changed_variant (output));
  g_rec_mutex_lock (&priv->lock);
  for (i = (gint) priv->peers->len - 1; i >= 0; i--)
    {
      PeerEntry *peer = priv->peers->pdata[i];

      if (peer == NULL || peer->skel == NULL)
	continue;
      if (!priv->auth_open && !peer->authenticated)
	continue;
      if (g_dbus_connection_is_closed (peer->conn))
	{
	  server_drop_peer_entry (self, peer, "already closed", TRUE);
	  continue;
	}
      st_service_emit_output_changed (peer->skel, item);
    }
  g_rec_mutex_unlock (&priv->lock);
  g_variant_unref (item);
}

static void
server_broadcast_stats_on_listen (STServer * self, STStats * stats)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  GVariant *tuple;
  gint i;

  tuple = g_variant_ref_sink (server_build_stats_variant (stats));
  g_rec_mutex_lock (&priv->lock);
  for (i = (gint) priv->peers->len - 1; i >= 0; i--)
    {
      PeerEntry *peer = priv->peers->pdata[i];

      if (peer == NULL || peer->skel == NULL)
	continue;
      if (!priv->auth_open && !peer->authenticated)
	continue;
      if (g_dbus_connection_is_closed (peer->conn))
	{
	  server_drop_peer_entry (self, peer, "already closed", TRUE);
	  continue;
	}
      st_service_emit_stats_changed (peer->skel, tuple);
    }
  g_rec_mutex_unlock (&priv->lock);
  g_variant_unref (tuple);
}

static gboolean
server_broadcast_input_idle (gpointer data)
{
  BroadcastJob *job = data;

  server_broadcast_input_on_listen (job->self, job->input);
  g_object_unref (job->self);
  g_object_unref (job->input);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static gboolean
server_broadcast_output_idle (gpointer data)
{
  BroadcastJob *job = data;

  server_broadcast_output_on_listen (job->self, job->output);
  g_object_unref (job->self);
  g_object_unref (job->output);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static gboolean
server_broadcast_stats_idle (gpointer data)
{
  BroadcastJob *job = data;

  server_broadcast_stats_on_listen (job->self, job->stats);
  g_object_unref (job->self);
  g_object_unref (job->stats);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static void
server_marshal_broadcast (STServer * self, BroadcastJob * job,
			  GMainContext * listen_ctx, GSourceFunc idle_cb)
{
  if (listen_ctx == NULL)
    {
      g_object_unref (job->self);
      if (job->input != NULL)
	g_object_unref (job->input);
      if (job->output != NULL)
	g_object_unref (job->output);
      if (job->stats != NULL)
	g_object_unref (job->stats);
      g_free (job);
      return;
    }

  if (g_main_context_is_owner (listen_ctx))
    {
      idle_cb (job);
      return;
    }

  g_main_context_invoke (listen_ctx, idle_cb, job);
}

static void
input_changed_callback (GObject * obj, GParamSpec * pspec, gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  BroadcastJob *job;

  (void) pspec;

  job = g_new0 (BroadcastJob, 1);
  job->self = g_object_ref (self);
  job->input = g_object_ref (ST_INPUT (obj));
  server_marshal_broadcast (self, job, priv->listen_context,
			    server_broadcast_input_idle);
}

static void
output_changed_callback (GObject * obj, GParamSpec * pspec,
			 gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  BroadcastJob *job;

  (void) pspec;

  job = g_new0 (BroadcastJob, 1);
  job->self = g_object_ref (self);
  job->output = g_object_ref (ST_OUTPUT (obj));
  server_marshal_broadcast (self, job, priv->listen_context,
			    server_broadcast_output_idle);
}

static void
stats_changed_callback (STStats * stats, gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  BroadcastJob *job;

  job = g_new0 (BroadcastJob, 1);
  job->self = g_object_ref (self);
  job->stats = g_object_ref (stats);
  server_marshal_broadcast (self, job, priv->listen_context,
			    server_broadcast_stats_idle);
}

static void
teardown_inputs_signals (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  guint i;

  if (priv->inputs == NULL)
    return;

  for (i = 0; i < priv->inputs->len; i++)
    g_signal_handlers_disconnect_by_data (priv->inputs->pdata[i], self);
}

static void
teardown_outputs_signals (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  guint i;

  if (priv->outputs == NULL)
    return;

  for (i = 0; i < priv->outputs->len; i++)
    g_signal_handlers_disconnect_by_data (priv->outputs->pdata[i], self);
}

static void
server_apply_io_notify_context (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  guint i;

  if (priv->listen_context == NULL)
    return;

  if (priv->inputs != NULL)
    {
      for (i = 0; i < priv->inputs->len; i++)
	st_input_set_notify_context (priv->inputs->pdata[i],
				     priv->listen_context);
    }

  if (priv->outputs != NULL)
    {
      for (i = 0; i < priv->outputs->len; i++)
	st_output_set_notify_context (priv->outputs->pdata[i],
				      priv->listen_context);
    }
}

static void
setup_inputs_signals (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  guint i;

  if (priv->inputs == NULL)
    return;

  for (i = 0; i < priv->inputs->len; i++)
    g_signal_connect (priv->inputs->pdata[i], "notify",
		      G_CALLBACK (input_changed_callback), self);
}

static void
setup_outputs_signals (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  guint i;

  if (priv->outputs == NULL)
    return;

  for (i = 0; i < priv->outputs->len; i++)
    g_signal_connect (priv->outputs->pdata[i], "notify",
		      G_CALLBACK (output_changed_callback), self);
}

static gboolean
on_new_connection (GDBusServer * server, GDBusConnection * connection,
		   gpointer user_data)
{
  STServer *self = user_data;
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  PeerEntry *peer;
  GError *error = NULL;
  guint n_peers;

  (void) server;

  LOGD ("STServer: new connection");

  peer = g_new0 (PeerEntry, 1);
  peer->conn = g_object_ref (connection);
  peer->skel = st_service_skeleton_new ();
  peer->peer_id = priv->next_peer_id++;
  peer->authenticated = priv->auth_open;
  peer->info = st_peer_connection_info (connection);

  g_object_set_data (G_OBJECT (connection), "st-server-self", self);
  g_signal_connect (connection, "closed", G_CALLBACK (connection_closed),
		    peer);

  server_connect_skeleton_handlers (self, peer);

  if (!server_export_peer (self, peer, &error))
    {
      LOGI ("STServer: reject connection: %s",
	    error != NULL ? error->message : "?");
      g_clear_error (&error);
      peer_entry_free (peer);
      return FALSE;
    }

  g_rec_mutex_lock (&priv->lock);
  g_ptr_array_add (priv->peers, peer);
  n_peers = priv->peers->len;
  g_rec_mutex_unlock (&priv->lock);

  server_emit_gobject_signal (self, SIGNAL_CLIENT_CONNECTED, peer->peer_id,
			      peer->info, FALSE, FALSE, FALSE);
  server_emit_gobject_signal (self, SIGNAL_PEER_COUNT_CHANGED, n_peers, NULL,
			      FALSE, FALSE, FALSE);

  return TRUE;
}

static void
server_clear_peers (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  while (priv->peers->len > 0)
    server_drop_peer_entry (self, priv->peers->pdata[0], NULL, FALSE);
}

void
st_server_stop (STServer * self)
{
  STServerPrivate *priv;

  g_return_if_fail (ST_IS_SERVER (self));
  priv = ST_SERVER_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->server != NULL)
    {
      g_dbus_server_stop (priv->server);
      g_clear_object (&priv->server);
    }
  priv->running = FALSE;
  server_clear_peers (self);
  g_rec_mutex_unlock (&priv->lock);
}

static void
st_server_finalize (GObject * object)
{
  STServer *self = ST_SERVER (object);
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (object);

  LOGD ("finalize STServer %p", object);

  priv->disposing = TRUE;
  st_server_stop (self);

  teardown_inputs_signals (self);
  teardown_outputs_signals (self);

  /* Stop collector before disconnecting stats / unreffing peers. */
  g_clear_object (&priv->stats_coll);
  if (priv->stats != NULL && priv->stats_changed_sid > 0)
    {
      g_signal_handler_disconnect (priv->stats, priv->stats_changed_sid);
      priv->stats_changed_sid = 0;
    }
  g_clear_object (&priv->stats);
  g_ptr_array_unref (priv->peers);

  g_free (priv->name);
  g_free (priv->auth_token);
  g_free (priv->auth_digest);
  g_free (priv->bind_address);
  g_clear_pointer (&priv->listen_context, g_main_context_unref);

  if (priv->inputs != NULL)
    g_ptr_array_unref (priv->inputs);
  if (priv->outputs != NULL)
    g_ptr_array_unref (priv->outputs);

  g_rec_mutex_clear (&priv->lock);

  G_OBJECT_CLASS (st_server_parent_class)->finalize (object);
}

static void
st_server_class_init (STServerClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->finalize = st_server_finalize;

  st_server_signals[SIGNAL_CLIENT_CONNECTED] =
    g_signal_new ("client-connected", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_UINT, G_TYPE_STRING);
  st_server_signals[SIGNAL_CLIENT_DISCONNECTED] =
    g_signal_new ("client-disconnected", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_UINT, G_TYPE_BOOLEAN);
  st_server_signals[SIGNAL_CLIENT_DROPPED] =
    g_signal_new ("client-dropped", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_UINT, G_TYPE_STRING);
  st_server_signals[SIGNAL_CLIENT_AUTHENTICATED] =
    g_signal_new ("client-authenticated", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_UINT);
  st_server_signals[SIGNAL_PEER_COUNT_CHANGED] =
    g_signal_new ("peer-count-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_UINT);
  st_server_signals[SIGNAL_IO_LIST_CHANGED] =
    g_signal_new ("io-list-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_BOOLEAN, G_TYPE_BOOLEAN);
}

static void
st_server_init (STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  g_rec_mutex_init (&priv->lock);
  priv->peers = g_ptr_array_new_full (0, peer_entry_array_free);
  priv->server = NULL;
  priv->name = NULL;
  priv->port = 0;
  memset (&priv->version, 0, sizeof priv->version);
  priv->inputs = NULL;
  priv->outputs = NULL;
  priv->stats = NULL;
  priv->stats_coll = NULL;
  priv->listen_context = NULL;
  priv->running = FALSE;
  priv->disposing = FALSE;
  priv->auth_token = NULL;
  priv->auth_digest = NULL;
  priv->auth_digest_len = 0;
  priv->auth_open = TRUE;
  priv->bind_address = g_strdup ("0.0.0.0");
  priv->next_peer_id = 1;
  priv->stats_changed_sid = 0;
}

STServer *
st_server_new (const gchar * name, const STVersion * version,
	       GPtrArray * inputs, GPtrArray * outputs)
{
  STServer *self;
  STServerPrivate *priv;

  self = g_object_new (ST_TYPE_SERVER, NULL);
  priv = ST_SERVER_GET_PRIVATE (self);

  priv->name = g_strdup (name);
  memcpy (&priv->version, version, sizeof (STVersion));
  priv->inputs = inputs;
  priv->outputs = outputs;

  if (inputs != NULL)
    g_ptr_array_ref (inputs);
  if (outputs != NULL)
    g_ptr_array_ref (outputs);

  setup_inputs_signals (self);
  setup_outputs_signals (self);

  priv->stats = st_stats_new (name);
  priv->stats_changed_sid =
    g_signal_connect (priv->stats, "changed",
		      G_CALLBACK (stats_changed_callback), self);

  priv->stats_coll =
    ST_STATS_COLLECTOR (st_process_stats_collector_new (priv->stats, 1000));

  LOGD ("Created server with name: %s", priv->name);
  return self;
}

const gchar *
st_server_get_name (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return priv->name;
}

gchar *
st_server_dup_name (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return g_strdup (priv->name);
}

gboolean
st_server_set_name (STServer * self, const gchar * name, GError ** error)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  (void) error;

  g_free (priv->name);
  priv->name = g_strdup (name);
  return TRUE;
}

const STVersion *
st_server_get_version (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return &priv->version;
}

STVersion *
st_server_dup_version (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return g_memdup2 (&priv->version, sizeof (STVersion));
}

gboolean
st_server_set_version (STServer * self, const STVersion * version,
		       GError ** error)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  (void) error;

  memcpy (&priv->version, version, sizeof (STVersion));
  return TRUE;
}

const GPtrArray *
st_server_get_inputs (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return priv->inputs;
}

GPtrArray *
st_server_dup_inputs (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  if (priv->inputs == NULL)
    return NULL;
  return g_ptr_array_copy (priv->inputs, copy_st_input, NULL);
}

gboolean
st_server_set_inputs (STServer * self, GPtrArray * inputs)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  teardown_inputs_signals (self);

  if (priv->inputs != NULL)
    g_ptr_array_unref (priv->inputs);

  priv->inputs = inputs;
  if (inputs != NULL)
    g_ptr_array_ref (inputs);

  setup_inputs_signals (self);
  server_apply_io_notify_context (self);
  server_broadcast_io_list_changed (self, TRUE, FALSE);
  return TRUE;
}

const GPtrArray *
st_server_get_outputs (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return priv->outputs;
}

GPtrArray *
st_server_dup_outputs (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  if (priv->outputs == NULL)
    return NULL;
  return g_ptr_array_copy (priv->outputs, copy_st_output, NULL);
}

gboolean
st_server_set_outputs (STServer * self, GPtrArray * outputs, GError * error)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  (void) error;

  teardown_outputs_signals (self);

  if (priv->outputs != NULL)
    g_ptr_array_unref (priv->outputs);

  priv->outputs = outputs;
  if (outputs != NULL)
    g_ptr_array_ref (outputs);

  setup_outputs_signals (self);
  server_apply_io_notify_context (self);
  server_broadcast_io_list_changed (self, FALSE, TRUE);
  return TRUE;
}

gboolean
st_server_start (STServer * self, guint16 port, GError ** error)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  gchar *guid;
  gchar address[0x100];
  const gchar *host;
  const gchar *client_addr;

  g_rec_mutex_lock (&priv->lock);
  if (priv->running || priv->server != NULL)
    {
      g_rec_mutex_unlock (&priv->lock);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
		   "STServer is already running");
      return FALSE;
    }

  if (priv->listen_context == NULL)
    priv->listen_context = g_main_context_ref_thread_default ();

  server_apply_io_notify_context (self);
  g_rec_mutex_unlock (&priv->lock);

  host = priv->bind_address != NULL ? priv->bind_address : "0.0.0.0";
  snprintf (address, sizeof address, "tcp:host=%s,port=%hu", host, port);

  guid = g_dbus_generate_guid ();
  LOGD ("STServer: listen %s", address);

  priv->port = port;
  priv->server = g_dbus_server_new_sync (address,
					 G_DBUS_SERVER_FLAGS_AUTHENTICATION_ALLOW_ANONYMOUS,
					 guid, NULL, NULL, error);
  g_free (guid);

  if (priv->server == NULL)
    return FALSE;

  client_addr = g_dbus_server_get_client_address (priv->server);
  if (client_addr != NULL)
    {
      const gchar *port_str = strstr (client_addr, "port=");

      if (port_str == NULL || sscanf (port_str + 5, "%u", &priv->port) != 1)
	LOGW ("STServer: error parsing bind address");
    }

  g_signal_connect (priv->server, "new-connection",
		    G_CALLBACK (on_new_connection), self);
  g_dbus_server_start (priv->server);

  g_rec_mutex_lock (&priv->lock);
  priv->running = TRUE;
  g_rec_mutex_unlock (&priv->lock);

  return TRUE;
}

guint16
st_server_get_port (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return priv->port;
}

guint
st_server_get_n_peers (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);
  guint n;

  g_rec_mutex_lock (&priv->lock);
  n = priv->peers->len;
  g_rec_mutex_unlock (&priv->lock);
  return n;
}

GPtrArray *
st_server_dup_peers (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);
  GPtrArray *out;
  guint i;

  out = g_ptr_array_new_full (0, (GDestroyNotify) st_server_peer_free);
  g_rec_mutex_lock (&priv->lock);
  for (i = 0; i < priv->peers->len; i++)
    {
      PeerEntry *peer = priv->peers->pdata[i];
      STServerPeer *copy;

      if (peer == NULL)
	continue;
      copy = g_new0 (STServerPeer, 1);
      copy->peer_id = peer->peer_id;
      copy->info = g_strdup (peer->info);
      g_ptr_array_add (out, copy);
    }
  g_rec_mutex_unlock (&priv->lock);
  return out;
}

STServerPeer *
st_server_dup_peer (const STServer * self, guint peer_id)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);
  PeerEntry *peer;
  STServerPeer *copy = NULL;

  g_rec_mutex_lock (&priv->lock);
  peer = server_find_peer_by_id (priv, peer_id);
  if (peer != NULL)
    {
      copy = g_new0 (STServerPeer, 1);
      copy->peer_id = peer->peer_id;
      copy->info = g_strdup (peer->info);
    }
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

void
st_server_set_listen_context (STServer * self, GMainContext * ctx)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  g_return_if_fail (ST_IS_SERVER (self));

  g_rec_mutex_lock (&priv->lock);
  if (ctx != NULL)
    g_main_context_ref (ctx);
  g_clear_pointer (&priv->listen_context, g_main_context_unref);
  priv->listen_context = ctx;
  g_rec_mutex_unlock (&priv->lock);

  server_apply_io_notify_context (self);
}

GMainContext *
st_server_get_listen_context (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);
  GMainContext *ctx;

  g_rec_mutex_lock (&priv->lock);
  ctx = priv->listen_context;
  if (ctx != NULL)
    g_main_context_ref (ctx);
  g_rec_mutex_unlock (&priv->lock);
  return ctx;
}

gboolean
st_server_get_running (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);
  gboolean running;

  g_rec_mutex_lock (&priv->lock);
  running = priv->running;
  g_rec_mutex_unlock (&priv->lock);
  return running;
}

gboolean
st_server_swap (STServer * self, guint16 port, GError ** error)
{
  st_server_stop (self);
  return st_server_start (self, port, error);
}

void
st_server_set_auth_token (STServer * self, const gchar * token)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  g_free (priv->auth_token);
  if (token == NULL || token[0] == '\0')
    priv->auth_token = NULL;
  else
    priv->auth_token = g_strdup (token);
  server_update_auth_digest (priv);
  g_rec_mutex_unlock (&priv->lock);
}

gchar *
st_server_get_auth_token (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);
  gchar *copy = NULL;

  g_rec_mutex_lock (&priv->lock);
  if (priv->auth_token != NULL)
    copy = g_strdup (priv->auth_token);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

void
st_server_set_bind_address (STServer * self, const gchar * addr)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE (self);
  const gchar *use = "0.0.0.0";

  if (addr != NULL && addr[0] != '\0')
    use = addr;

  g_free (priv->bind_address);
  priv->bind_address = g_strdup (use);
}

gchar *
st_server_get_bind_address (const STServer * self)
{
  STServerPrivate *priv = ST_SERVER_GET_PRIVATE ((STServer *) self);

  return g_strdup (priv->bind_address != NULL ? priv->bind_address
		   : "0.0.0.0");
}
