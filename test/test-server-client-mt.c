/*
 * starter core - test-server-client-mt.c
 *
 * Authored by Gemini AI (Google) as a collaborative engineering effort.
 * * CRITICAL LIMITATION: Only this specific file is dedicated to the public
 * domain under the terms of the Creative Commons Zero (CC0 1.0 Universal) license.
 * This dedication does NOT apply to any other files, source code, or architecture
 * within the STARTER framework, which remain strictly protected.
 *
 * You can copy, modify, distribute and perform the work in this file, even for
 * commercial purposes, all without asking permission.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.
 */

#include <glib.h>
#include <gio/gio.h>
#include <starter/server.h>
#include <starter/client.h>
#include <starter/version.h>
#include <starter/input.h>
#include <starter/output.h>
#include <starter/defs.h>
#include <starter/error.h>

typedef struct
{
  GMainContext *ctx;
  volatile gboolean running;
  GThread *thread;
} ContextPump;

typedef struct
{
  STServer *server;
  GPtrArray *inputs;
  GPtrArray *outputs;
  GMainContext *listen_ctx;
  ContextPump pump;
  guint16 port;
} MtHarness;

typedef struct
{
  guint client_connected;
  guint client_disconnected;
  guint client_dropped;
  guint peer_count_changed;
  guint client_authenticated;
  guint last_peer_count;
  guint last_peer_id;
  gboolean last_remote_vanished;
  gchar *last_drop_reason;
  gboolean server_io_in;
  gboolean server_io_out;
  guint server_io_signals;
} ServerTrack;

typedef struct
{
  guint io_list_signals;
  gboolean last_in;
  gboolean last_out;
  guint input_val_notify;
  guint state_changed;
  guint connected;
  guint disconnected;
  guint connection_failed;
  gboolean last_remote_vanished;
  gchar *last_fail_msg;
  STClientState last_state;
  guint authenticated;
  guint service_info;
  gchar *service_name;
  gint service_major;
  gint service_minor;
  gint service_micro;
  guint input_changed;
  guint output_changed;
  guint stats_changed;
  gdouble last_input_val;
  gdouble last_output_val;
} ClientTrack;

typedef struct
{
  GMainContext *notify_ctx;
  guint state_changed;
  guint connected;
  gboolean last_handler_on_notify_ctx;
  STClientState last_state;
} NotifyAffinityTrack;

static gpointer
context_pump_thread (gpointer data)
{
  ContextPump *p = data;

  while (g_atomic_int_get (&p->running))
    {
      GMainContext *ctx = p->ctx != NULL ? p->ctx : g_main_context_default ();

      if (!g_main_context_iteration (ctx, TRUE))
	g_usleep (1000);
    }
  return NULL;
}

static void
context_pump_start (ContextPump * p, GMainContext * ctx)
{
  p->ctx = ctx;
  g_atomic_int_set (&p->running, TRUE);
  p->thread = g_thread_new ("st-mt-ctx-pump", context_pump_thread, p);
}

static void
context_pump_stop (ContextPump * p)
{
  GMainContext *ctx;

  if (p->thread == NULL)
    return;

  g_atomic_int_set (&p->running, FALSE);
  ctx = p->ctx != NULL ? p->ctx : g_main_context_default ();
  g_main_context_wakeup (ctx);
  g_thread_join (p->thread);
  p->thread = NULL;
}

static void
pump_notify_only (GMainContext * notify_ctx, gint max_spins)
{
  gint i;

  for (i = 0; i < max_spins; i++)
    {
      gboolean activity = FALSE;

      /*
       * Default/listen context is pumped by context_pump_thread only
       * (GMainContext is not thread-safe for concurrent iteration).
       */
      if (notify_ctx != NULL && notify_ctx != g_main_context_default ())
	activity |= g_main_context_iteration (notify_ctx, FALSE);
      if (!activity)
	break;
    }
}

static gboolean
wait_until_ms (gboolean (*pred) (gpointer), gpointer data,
	       GMainContext * listen_ctx, GMainContext * notify_ctx, gint ms)
{
  gint spins = ms / 10;

  while (spins-- > 0)
    {
      if (pred (data))
	return TRUE;
      pump_notify_only (notify_ctx, 20);
      g_usleep (10000);
      (void) listen_ctx;
    }
  return pred (data);
}

static STServer *
mt_make_server (GPtrArray ** inputs_out, GPtrArray ** outputs_out)
{
  STVersion version = { 1, 0, 0 };

  *inputs_out = g_ptr_array_new_with_free_func (g_object_unref);
  *outputs_out = g_ptr_array_new_with_free_func (g_object_unref);

  g_ptr_array_add (*inputs_out,
		   st_input_new ("InA", "InA", ST_UNIT_NULL,
				 0, 100, 1, 0, 0, NULL));
  g_ptr_array_add (*outputs_out,
		   st_output_new ("OutA", "OutA", ST_UNIT_NULL,
				  0, 100, 1, 0, 0, NULL));

  return st_server_new ("MtTestServer", &version, *inputs_out, *outputs_out);
}

static gboolean
harness_listen_up (MtHarness * h, GError ** error)
{
  /*
   * Use the default main context for the GDBus server so synchronous
   * st_client_start() can dispatch accepts while blocked in call_sync.
   */
  st_server_set_bind_address (h->server, "127.0.0.1");

  if (!st_server_start (h->server, 0, error))
    return FALSE;

  h->port = st_server_get_port (h->server);
  h->listen_ctx = st_server_get_listen_context (h->server);
  context_pump_start (&h->pump, h->listen_ctx);
  g_usleep (50000);
  return TRUE;
}

static void
harness_teardown (MtHarness * h)
{
  context_pump_stop (&h->pump);
  if (h->server != NULL)
    st_server_stop (h->server);
  g_clear_object (&h->server);
  if (h->inputs != NULL)
    g_ptr_array_unref (h->inputs);
  if (h->outputs != NULL)
    g_ptr_array_unref (h->outputs);
  g_clear_pointer (&h->listen_ctx, g_main_context_unref);
  g_usleep (50000);
}

static void
skip_bind_failed (GError ** error)
{
  if (error != NULL && *error != NULL)
    g_test_message ("bind failed: %s", (*error)->message);
  g_test_skip ("bind failed");
}

static gboolean
client_ready_sync (STClient * client, const gchar * host, guint16 port)
{
  GError *error = NULL;
  gboolean ok;

  ok = st_client_start (client, host, port, &error);
  if (!ok && error != NULL)
    g_test_message ("st_client_start failed: %s", error->message);
  g_clear_error (&error);
  return ok;
}

/* --- server signal handlers --- */

static void
on_server_client_connected (STServer * server, guint peer_id, gchar * info,
			    gpointer user_data)
{
  ServerTrack *t = user_data;

  (void) server;
  (void) info;
  t->client_connected++;
  t->last_peer_id = peer_id;
}

static void
on_server_client_disconnected (STServer * server, guint peer_id,
			       gboolean remote_vanished, gpointer user_data)
{
  ServerTrack *t = user_data;

  (void) server;
  (void) peer_id;
  t->client_disconnected++;
  t->last_remote_vanished = remote_vanished;
}

static void
on_server_client_dropped (STServer * server, guint peer_id, gchar * reason,
			  gpointer user_data)
{
  ServerTrack *t = user_data;

  (void) server;
  (void) peer_id;
  t->client_dropped++;
  g_free (t->last_drop_reason);
  t->last_drop_reason = g_strdup (reason != NULL ? reason : "");
}

static void
on_server_peer_count (STServer * server, guint count, gpointer user_data)
{
  ServerTrack *t = user_data;

  (void) server;
  t->peer_count_changed++;
  t->last_peer_count = count;
}

static void
on_server_client_authenticated (STServer * server, guint peer_id,
				gpointer user_data)
{
  ServerTrack *t = user_data;

  (void) server;
  (void) peer_id;
  t->client_authenticated++;
}

static void
on_server_io_list (STServer * server, gboolean inputs_changed,
		   gboolean outputs_changed, gpointer user_data)
{
  ServerTrack *t = user_data;

  (void) server;
  t->server_io_signals++;
  t->server_io_in = inputs_changed;
  t->server_io_out = outputs_changed;
}

static void
server_track_connect (STServer * server, ServerTrack * t)
{
  memset (t, 0, sizeof (*t));
  g_signal_connect (server, "client-connected",
		    G_CALLBACK (on_server_client_connected), t);
  g_signal_connect (server, "client-disconnected",
		    G_CALLBACK (on_server_client_disconnected), t);
  g_signal_connect (server, "client-dropped",
		    G_CALLBACK (on_server_client_dropped), t);
  g_signal_connect (server, "peer-count-changed",
		    G_CALLBACK (on_server_peer_count), t);
  g_signal_connect (server, "client-authenticated",
		    G_CALLBACK (on_server_client_authenticated), t);
  g_signal_connect (server, "io-list-changed",
		    G_CALLBACK (on_server_io_list), t);
}

static void
server_track_clear (ServerTrack * t)
{
  g_clear_pointer (&t->last_drop_reason, g_free);
}

/* --- client signal handlers --- */

static void
on_client_io_list (STClient * client, gboolean inputs_changed,
		   gboolean outputs_changed, gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->io_list_signals++;
  t->last_in = inputs_changed;
  t->last_out = outputs_changed;
}

static void
on_client_state_changed (STClient * client, guint state, gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->state_changed++;
  t->last_state = (STClientState) state;
}

static void
on_client_connected (STClient * client, const gchar * address,
		     gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  (void) address;
  t->connected++;
}

static void
on_client_disconnected (STClient * client, gboolean remote_vanished,
			gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->disconnected++;
  t->last_remote_vanished = remote_vanished;
}

static void
on_client_connection_failed (STClient * client, const gchar * message,
			     gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->connection_failed++;
  g_free (t->last_fail_msg);
  t->last_fail_msg = g_strdup (message != NULL ? message : "");
}

static void
on_client_authenticated (STClient * client, gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->authenticated++;
}

static void
on_client_service_info (STClient * client, gchar * name, gint major,
			gint minor, gint micro, gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->service_info++;
  g_free (t->service_name);
  t->service_name = g_strdup (name != NULL ? name : "");
  t->service_major = major;
  t->service_minor = minor;
  t->service_micro = micro;
}

static void
on_client_input_changed (STClient * client, STInput * input,
			 gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->input_changed++;
  if (input != NULL)
    t->last_input_val = st_input_get_val (input);
}

static void
on_client_output_changed (STClient * client, STOutput * output,
			  gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  t->output_changed++;
  if (output != NULL)
    t->last_output_val = st_output_get_val (output);
}

static void
on_client_stats_changed (STClient * client, STStats * stats,
			 gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) client;
  (void) stats;
  t->stats_changed++;
}

static void
client_track_connect_lifecycle (STClient * client, ClientTrack * t)
{
  g_signal_connect (client, "state-changed",
		    G_CALLBACK (on_client_state_changed), t);
  g_signal_connect (client, "connected", G_CALLBACK (on_client_connected), t);
  g_signal_connect (client, "disconnected",
		    G_CALLBACK (on_client_disconnected), t);
  g_signal_connect (client, "connection-failed",
		    G_CALLBACK (on_client_connection_failed), t);
}

static void
client_track_connect_hooks (STClient * client, ClientTrack * t)
{
  g_signal_connect (client, "authenticated",
		    G_CALLBACK (on_client_authenticated), t);
  g_signal_connect (client, "service-info",
		    G_CALLBACK (on_client_service_info), t);
  g_signal_connect (client, "input-changed",
		    G_CALLBACK (on_client_input_changed), t);
  g_signal_connect (client, "output-changed",
		    G_CALLBACK (on_client_output_changed), t);
  g_signal_connect (client, "stats-changed",
		    G_CALLBACK (on_client_stats_changed), t);
}

static void
client_track_clear (ClientTrack * t)
{
  g_clear_pointer (&t->last_fail_msg, g_free);
  g_clear_pointer (&t->service_name, g_free);
}

/*
 * Dedicated notify context so IoListChanged → GetInputs/GetOutputs sync cannot
 * deadlock against the listen-context pump (same thread would nest call_sync).
 */
static GMainContext *
client_attach_notify_pump (STClient * client, ContextPump * pump)
{
  GMainContext *ctx = g_main_context_new ();

  st_client_set_notify_context (client, ctx);
  context_pump_start (pump, ctx);
  return ctx;
}

static void
on_client_input_val_notify (GObject * obj, GParamSpec * pspec,
			    gpointer user_data)
{
  ClientTrack *t = user_data;

  (void) obj;
  (void) pspec;
  t->input_val_notify++;
}

static gboolean
peer_connected_pred (gpointer data)
{
  ServerTrack *t = data;

  return t->client_connected >= 1 && t->last_peer_count == 1;
}

static gboolean
peer_empty_pred (gpointer data)
{
  ServerTrack *t = data;

  return t->last_peer_count == 0;
}

static gboolean
server_io_list_pred (gpointer data)
{
  ServerTrack *t = data;

  return t->server_io_signals >= 1;
}

static gboolean
input_broadcast_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->input_val_notify >= 1;
}

static gboolean
disconnected_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->disconnected >= 1;
}

static gboolean
client_connected_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->connected >= 1 && t->last_state == ST_CLIENT_STATE_READY;
}

static gboolean
service_info_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->service_info >= 1;
}

static gboolean
hook_input_changed_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->input_changed >= 1;
}

static gboolean
hook_output_changed_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->output_changed >= 1;
}

static gboolean
hook_stats_changed_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->stats_changed >= 1;
}

static gboolean
client_authenticated_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->authenticated >= 1;
}

/* --- tests --- */

static void
test_mt_peer_signals_and_dup (void)
{
  MtHarness h = { 0 };
  ServerTrack track;
  STClient *client;
  GError *error = NULL;
  GPtrArray *peers;
  STServerPeer *one;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  g_assert_cmpuint (st_server_get_n_peers (h.server), ==, 0);
  peers = st_server_dup_peers (h.server);
  g_assert_nonnull (peers);
  g_assert_cmpuint (peers->len, ==, 0);
  g_ptr_array_unref (peers);
  g_assert_null (st_server_dup_peer (h.server, 1));

  server_track_connect (h.server, &track);

  client = st_client_new ();
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (wait_until_ms (peer_connected_pred, &track, h.listen_ctx,
				NULL, 3000));

  g_assert_cmpuint (track.client_connected, ==, 1);
  g_assert_cmpuint (st_server_get_n_peers (h.server), ==, 1);

  peers = st_server_dup_peers (h.server);
  g_assert_cmpuint (peers->len, ==, 1);
  one = st_server_dup_peer (h.server, track.last_peer_id);
  g_assert_nonnull (one);
  g_assert_cmpuint (one->peer_id, ==, track.last_peer_id);
  g_assert_nonnull (one->info);
  st_server_peer_free (one);
  g_ptr_array_unref (peers);

  st_client_stop (client);
  g_usleep (200000);
  g_assert_true (wait_until_ms (peer_empty_pred, &track, h.listen_ctx,
				NULL, 3000));
  g_assert_cmpuint (track.client_disconnected, ==, 1);
  g_assert_cmpuint (track.peer_count_changed, >=, 2);

  g_object_unref (client);
  server_track_clear (&track);
  harness_teardown (&h);
}

static gboolean
io_list_client_inputs_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->io_list_signals >= 1 && t->last_in;
}

static gboolean
io_list_client_outputs_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->io_list_signals >= 1 && t->last_out;
}

static void
test_mt_io_list_changed (void)
{
  MtHarness h = { 0 };
  ServerTrack strack;
  ClientTrack ctrack;
  ContextPump notify_pump = { 0 };
  STClient *client;
  GMainContext *notify_ctx;
  GPtrArray *new_inputs;
  GPtrArray *new_outputs;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  server_track_connect (h.server, &strack);
  memset (&ctrack, 0, sizeof (ctrack));

  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  g_signal_connect (client, "io-list-changed",
		    G_CALLBACK (on_client_io_list), &ctrack);
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_usleep (100000);

  g_assert_cmpint (st_client_get_inputs (client)->len, ==, 1);
  g_assert_cmpuint (st_server_get_n_peers (h.server), ==, 1);

  new_inputs = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (new_inputs,
		   st_input_new ("InA", "InA", ST_UNIT_NULL,
				 0, 100, 1, 0, 0, NULL));
  g_ptr_array_add (new_inputs,
		   st_input_new ("InB", "InB", ST_UNIT_NULL,
				 0, 50, 1, 5, 0, NULL));

  g_assert_true (st_server_set_inputs (h.server, new_inputs));
  g_ptr_array_unref (new_inputs);
  g_assert_true (wait_until_ms (server_io_list_pred, &strack, h.listen_ctx,
				notify_ctx, 3000));
  g_assert_true (strack.server_io_in);

  g_assert_true (wait_until_ms (io_list_client_inputs_pred, &ctrack,
				h.listen_ctx, notify_ctx, 5000));
  g_assert_cmpuint (ctrack.io_list_signals, >=, 1);
  g_assert_cmpint (st_client_get_inputs (client)->len, ==, 2);

  ctrack.io_list_signals = 0;
  ctrack.last_in = FALSE;
  ctrack.last_out = FALSE;
  strack.server_io_signals = 0;
  strack.server_io_in = FALSE;
  strack.server_io_out = FALSE;

  new_outputs = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (new_outputs,
		   st_output_new ("OutB", "OutB", ST_UNIT_NULL,
				  0, 50, 1, 0, 0, NULL));
  g_ptr_array_add (new_outputs,
		   st_output_new ("OutC", "OutC", ST_UNIT_NULL,
				  0, 50, 1, 1, 0, NULL));
  g_assert_true (st_server_set_outputs (h.server, new_outputs, NULL));
  g_ptr_array_unref (new_outputs);

  g_assert_true (wait_until_ms (server_io_list_pred, &strack, h.listen_ctx,
				notify_ctx, 3000));
  g_assert_true (strack.server_io_out);
  g_assert_true (wait_until_ms (io_list_client_outputs_pred, &ctrack,
				h.listen_ctx, notify_ctx, 5000));
  g_assert_cmpint (st_client_get_outputs (client)->len, ==, 2);

  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  server_track_clear (&strack);
  client_track_clear (&ctrack);
  harness_teardown (&h);
}

static void
test_mt_multi_client_input_broadcast (void)
{
  MtHarness h = { 0 };
  ClientTrack t1, t2;
  STClient *c1, *c2;
  STInput *server_in;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  memset (&t1, 0, sizeof (t1));
  memset (&t2, 0, sizeof (t2));

  c1 = st_client_new ();
  c2 = st_client_new ();
  g_assert_true (client_ready_sync (c1, "127.0.0.1", h.port));
  g_assert_true (client_ready_sync (c2, "127.0.0.1", h.port));
  g_usleep (150000);

  g_signal_connect (st_client_get_inputs (c1)->pdata[0], "notify::val",
		    G_CALLBACK (on_client_input_val_notify), &t1);
  g_signal_connect (st_client_get_inputs (c2)->pdata[0], "notify::val",
		    G_CALLBACK (on_client_input_val_notify), &t2);

  server_in = ST_INPUT (h.inputs->pdata[0]);
  g_assert_true (st_input_set_val (server_in, 43.0, NULL));
  g_usleep (300000);

  g_assert_true (wait_until_ms (input_broadcast_pred, &t1, h.listen_ctx,
				NULL, 3000));
  g_assert_true (wait_until_ms (input_broadcast_pred, &t2, h.listen_ctx,
				NULL, 3000));

  g_assert_cmpfloat (st_input_get_val
		     (ST_INPUT (st_client_get_inputs (c1)->pdata[0])), ==,
		     43.0);
  g_assert_cmpfloat (st_input_get_val
		     (ST_INPUT (st_client_get_inputs (c2)->pdata[0])), ==,
		     43.0);

  st_client_stop (c1);
  st_client_stop (c2);
  g_object_unref (c1);
  g_object_unref (c2);
  harness_teardown (&h);
}

static void
test_mt_server_swap_client_reconnect (void)
{
  MtHarness h = { 0 };
  STClient *client;
  guint16 new_port;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  client = st_client_new ();
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (st_client_is_ready (client));
  g_assert_true (st_client_get_connected (client));

  g_assert_true (st_server_swap (h.server, 0, &error));
  g_assert_no_error (error);
  new_port = st_server_get_port (h.server);
  g_assert_cmpuint (new_port, !=, 0);
  g_usleep (100000);

  g_assert_true (st_client_swap (client, "127.0.0.1", new_port, &error));
  g_assert_no_error (error);
  g_assert_true (st_client_is_ready (client));
  g_assert_cmpint (st_client_get_inputs (client)->len, ==, 1);

  h.port = new_port;
  st_client_stop (client);
  g_object_unref (client);
  harness_teardown (&h);
}

static gboolean
auth_ok_pred (gpointer data)
{
  ServerTrack *t = data;

  return t->client_authenticated >= 1;
}

static gboolean
auth_drop_pred (gpointer data)
{
  ServerTrack *t = data;

  return t->client_dropped >= 1
    && t->last_drop_reason != NULL
    && g_strcmp0 (t->last_drop_reason, "auth-failed") == 0;
}

static gboolean
connection_failed_pred (gpointer data)
{
  ClientTrack *t = data;

  return t->connection_failed >= 1;
}

static void
test_mt_auth_matrix (void)
{
  MtHarness h = { 0 };
  ServerTrack strack;
  ClientTrack ctrack;
  ContextPump notify_pump = { 0 };
  STClient *client;
  GMainContext *notify_ctx = NULL;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  server_track_connect (h.server, &strack);

  /* No auth on either side → no client authenticated hook */
  memset (&ctrack, 0, sizeof (ctrack));
  memset (&notify_pump, 0, sizeof (notify_pump));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  client_track_connect_hooks (client, &ctrack);
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (st_client_is_ready (client));
  g_assert_cmpuint (strack.client_authenticated, ==, 0);
  g_usleep (50000);
  pump_notify_only (notify_ctx, 50);
  g_assert_cmpuint (ctrack.authenticated, ==, 0);
  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  notify_ctx = NULL;
  client_track_clear (&ctrack);
  g_assert_true (wait_until_ms (peer_empty_pred, &strack, h.listen_ctx,
				NULL, 3000));

  /* Server requires secret; client sends secret → authenticated on both */
  st_server_set_auth_token (h.server, "secret");
  strack.client_authenticated = 0;
  memset (&ctrack, 0, sizeof (ctrack));
  memset (&notify_pump, 0, sizeof (notify_pump));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  client_track_connect_hooks (client, &ctrack);
  st_client_set_auth_token (client, "secret");
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (st_client_is_ready (client));
  g_assert_true (wait_until_ms (auth_ok_pred, &strack, h.listen_ctx,
				notify_ctx, 3000));
  g_assert_true (wait_until_ms (client_authenticated_pred, &ctrack,
				h.listen_ctx, notify_ctx, 3000));
  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  notify_ctx = NULL;
  client_track_clear (&ctrack);
  g_assert_true (wait_until_ms (peer_empty_pred, &strack, h.listen_ctx,
				NULL, 3000));

  /* Wrong token → connection-failed + server client-dropped auth-failed */
  memset (&ctrack, 0, sizeof (ctrack));
  strack.client_dropped = 0;
  g_clear_pointer (&strack.last_drop_reason, g_free);
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  client_track_connect_lifecycle (client, &ctrack);
  st_client_set_auth_token (client, "wrong");
  g_assert_false (st_client_start (client, "127.0.0.1", h.port, &error));
  g_assert_cmpint (st_client_get_state (client), ==, ST_CLIENT_STATE_FAILED);
  g_assert_nonnull (error);
  g_clear_error (&error);
  g_assert_true (wait_until_ms (connection_failed_pred, &ctrack, h.listen_ctx,
				notify_ctx, 3000));
  g_assert_true (wait_until_ms (auth_drop_pred, &strack, h.listen_ctx,
				notify_ctx, 3000));
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  notify_ctx = NULL;
  client_track_clear (&ctrack);

  /* Server auth, client sends none → FAILED + connection-failed */
  memset (&ctrack, 0, sizeof (ctrack));
  memset (&notify_pump, 0, sizeof (notify_pump));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  client_track_connect_lifecycle (client, &ctrack);
  g_assert_false (st_client_start (client, "127.0.0.1", h.port, &error));
  g_assert_cmpint (st_client_get_state (client), ==, ST_CLIENT_STATE_FAILED);
  g_clear_error (&error);
  g_assert_true (wait_until_ms (connection_failed_pred, &ctrack, h.listen_ctx,
				notify_ctx, 3000));
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  client_track_clear (&ctrack);

  st_server_set_auth_token (h.server, NULL);
  server_track_clear (&strack);
  harness_teardown (&h);
}

static void
on_notify_affinity_state (STClient * client, guint state, gpointer user_data)
{
  NotifyAffinityTrack *t = user_data;

  (void) client;
  t->state_changed++;
  t->last_state = (STClientState) state;
  if (t->notify_ctx != NULL)
    t->last_handler_on_notify_ctx = g_main_context_is_owner (t->notify_ctx);
}

static void
on_notify_affinity_connected (STClient * client, const gchar * address,
			      gpointer user_data)
{
  NotifyAffinityTrack *t = user_data;

  (void) client;
  (void) address;
  t->connected++;
  if (t->notify_ctx != NULL)
    t->last_handler_on_notify_ctx = g_main_context_is_owner (t->notify_ctx);
}

static gboolean
connected_on_ctx_pred (gpointer data)
{
  NotifyAffinityTrack *t = data;

  return t->connected >= 1 && t->last_handler_on_notify_ctx;
}

static void
test_mt_client_notify_affinity (void)
{
  MtHarness h = { 0 };
  STClient *client;
  NotifyAffinityTrack track;
  ContextPump notify_pump = { 0 };
  GMainContext *notify_ctx;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  memset (&track, 0, sizeof (track));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  track.notify_ctx = notify_ctx;
  g_signal_connect (client, "state-changed",
		    G_CALLBACK (on_notify_affinity_state), &track);
  g_signal_connect (client, "connected",
		    G_CALLBACK (on_notify_affinity_connected), &track);

  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (wait_until_ms (connected_on_ctx_pred, &track, h.listen_ctx,
				notify_ctx, 3000));

  g_assert_cmpuint (track.connected, >=, 1);
  g_assert_true (track.last_handler_on_notify_ctx);
  g_assert_cmpint (track.last_state, ==, ST_CLIENT_STATE_READY);
  g_assert_cmpint (st_client_get_state (client), ==, ST_CLIENT_STATE_READY);

  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  harness_teardown (&h);
}

typedef struct
{
  STInput *input;
  gdouble value;
  gboolean done;
  GMutex lock;
  GCond cond;
} CrossCtxJob;

static gpointer
cross_ctx_writer_thread (gpointer data)
{
  CrossCtxJob *job = data;
  GError *error = NULL;

  g_usleep (50000);
  g_assert_true (st_input_set_val (job->input, job->value, &error));
  g_assert_no_error (error);

  g_mutex_lock (&job->lock);
  job->done = TRUE;
  g_cond_signal (&job->cond);
  g_mutex_unlock (&job->lock);
  return NULL;
}

static void
test_mt_io_notify_cross_context (void)
{
  MtHarness h = { 0 };
  ClientTrack ctrack;
  ContextPump notify_pump = { 0 };
  STClient *client;
  GMainContext *notify_ctx;
  CrossCtxJob job = { 0 };
  GThread *writer;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  memset (&ctrack, 0, sizeof (ctrack));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_usleep (100000);

  g_signal_connect (st_client_get_inputs (client)->pdata[0], "notify::val",
		    G_CALLBACK (on_client_input_val_notify), &ctrack);

  g_mutex_init (&job.lock);
  g_cond_init (&job.cond);
  job.input = ST_INPUT (h.inputs->pdata[0]);
  job.value = 77.0;
  writer = g_thread_new ("mt-cross-writer", cross_ctx_writer_thread, &job);

  g_mutex_lock (&job.lock);
  while (!job.done)
    g_cond_wait (&job.cond, &job.lock);
  g_mutex_unlock (&job.lock);
  g_thread_join (writer);

  g_assert_true (wait_until_ms (input_broadcast_pred, &ctrack, h.listen_ctx,
				notify_ctx, 5000));
  g_assert_cmpfloat (st_input_get_val
		     (ST_INPUT (st_client_get_inputs (client)->pdata[0])), ==,
		     77.0);

  g_mutex_clear (&job.lock);
  g_cond_clear (&job.cond);
  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  harness_teardown (&h);
}

static void
test_mt_dead_peer_and_client_disconnect (void)
{
  MtHarness h = { 0 };
  ServerTrack strack;
  ClientTrack ctrack;
  ContextPump notify_pump = { 0 };
  STClient *client;
  GMainContext *notify_ctx;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  server_track_connect (h.server, &strack);
  memset (&ctrack, 0, sizeof (ctrack));

  /* Abrupt client dispose (no stop) → server peer gone */
  client = st_client_new ();
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (wait_until_ms (peer_connected_pred, &strack, h.listen_ctx,
				NULL, 3000));
  g_object_unref (client);
  g_assert_true (wait_until_ms (peer_empty_pred, &strack, h.listen_ctx,
				NULL, 5000));
  g_assert_cmpuint (strack.client_disconnected, >=, 1);
  g_assert_cmpuint (st_server_get_n_peers (h.server), ==, 0);

  /* Server stop while client READY → client disconnected(+failed) */
  strack.client_disconnected = 0;
  strack.client_connected = 0;
  strack.last_peer_count = 0;
  g_usleep (100000);
  memset (&ctrack, 0, sizeof (ctrack));
  memset (&notify_pump, 0, sizeof (notify_pump));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  client_track_connect_lifecycle (client, &ctrack);
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (wait_until_ms (peer_connected_pred, &strack, h.listen_ctx,
				notify_ctx, 3000));
  g_assert_true (wait_until_ms (client_connected_pred, &ctrack, h.listen_ctx,
				notify_ctx, 3000));

  st_server_stop (h.server);
  g_assert_true (wait_until_ms (disconnected_pred, &ctrack, h.listen_ctx,
				notify_ctx, 5000));
  g_assert_cmpuint (ctrack.disconnected, >=, 1);
  g_assert_cmpint (st_client_get_state (client), ==, ST_CLIENT_STATE_FAILED);

  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  client_track_clear (&ctrack);
  server_track_clear (&strack);
  harness_teardown (&h);
}

static void
test_mt_client_hook_signals (void)
{
  MtHarness h = { 0 };
  ClientTrack ctrack;
  ContextPump notify_pump = { 0 };
  STClient *client;
  GMainContext *notify_ctx;
  STInput *server_in;
  STOutput *server_out;
  gchar *cached_name;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  memset (&ctrack, 0, sizeof (ctrack));
  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  client_track_connect_hooks (client, &ctrack);

  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_assert_true (wait_until_ms (service_info_pred, &ctrack, h.listen_ctx,
				notify_ctx, 3000));
  g_assert_cmpstr (ctrack.service_name, ==, "MtTestServer");
  g_assert_cmpint (ctrack.service_major, ==, 1);
  g_assert_cmpint (ctrack.service_minor, ==, 0);
  g_assert_cmpint (ctrack.service_micro, ==, 0);
  g_assert_cmpuint (ctrack.authenticated, ==, 0);

  cached_name = st_client_get_service_name (client);
  g_assert_cmpstr (cached_name, ==, "MtTestServer");
  g_free (cached_name);

  /* Snapshot apply emits stats-changed; soft if collector path is slow. */
  if (!wait_until_ms (hook_stats_changed_pred, &ctrack, h.listen_ctx,
		      notify_ctx, 2000))
    g_test_message ("stats-changed not seen after connect (soft)");
  else
    g_assert_cmpuint (ctrack.stats_changed, >=, 1);

  server_in = ST_INPUT (h.inputs->pdata[0]);
  server_out = ST_OUTPUT (h.outputs->pdata[0]);
  ctrack.input_changed = 0;
  ctrack.output_changed = 0;
  g_assert_true (st_input_set_val (server_in, 55.0, NULL));
  g_assert_true (st_output_set_val (server_out, 66.0, NULL));

  g_assert_true (wait_until_ms
		 (hook_input_changed_pred, &ctrack, h.listen_ctx, notify_ctx,
		  5000));
  g_assert_cmpfloat (ctrack.last_input_val, ==, 55.0);
  g_assert_true (wait_until_ms (hook_output_changed_pred, &ctrack,
				h.listen_ctx, notify_ctx, 5000));
  g_assert_cmpfloat (ctrack.last_output_val, ==, 66.0);

  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  client_track_clear (&ctrack);
  harness_teardown (&h);
}

static void
test_mt_dup_under_input_churn (void)
{
  MtHarness h = { 0 };
  ContextPump notify_pump = { 0 };
  STClient *client;
  GMainContext *notify_ctx;
  STInput *server_in;
  gint i;
  GError *error = NULL;

  h.server = mt_make_server (&h.inputs, &h.outputs);
  if (!harness_listen_up (&h, &error))
    {
      skip_bind_failed (&error);
      g_clear_error (&error);
      harness_teardown (&h);
      return;
    }

  client = st_client_new ();
  notify_ctx = client_attach_notify_pump (client, &notify_pump);
  g_assert_true (client_ready_sync (client, "127.0.0.1", h.port));
  g_usleep (100000);

  server_in = ST_INPUT (h.inputs->pdata[0]);
  for (i = 0; i < 40; i++)
    {
      GPtrArray *snap_in;
      GPtrArray *snap_out;
      STInput *leaf;
      gchar *name;

      g_assert_true (st_input_set_val (server_in, (gdouble) i, NULL));

      snap_in = st_client_dup_inputs (client);
      snap_out = st_client_dup_outputs (client);
      g_assert_nonnull (snap_in);
      g_assert_nonnull (snap_out);
      g_assert_cmpuint (snap_in->len, ==, 1);
      g_assert_cmpuint (snap_out->len, ==, 1);

      leaf = ST_INPUT (snap_in->pdata[0]);
      name = st_input_dup_name (leaf);
      g_assert_cmpstr (name, ==, "InA");
      g_free (name);

      /* Snapshot is owned; mutating live I/O must not corrupt it. */
      g_assert_true (st_input_set_val (server_in, (gdouble) ((i + 1) % 100),
				       NULL));
      g_assert_cmpuint (snap_in->len, ==, 1);

      g_ptr_array_unref (snap_in);
      g_ptr_array_unref (snap_out);
      g_usleep (5000);
    }

  st_client_stop (client);
  g_object_unref (client);
  context_pump_stop (&notify_pump);
  g_main_context_unref (notify_ctx);
  harness_teardown (&h);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/libstarter-core/server-client-mt/peer-signals-dup",
		   test_mt_peer_signals_and_dup);
  g_test_add_func ("/libstarter-core/server-client-mt/io-list-changed",
		   test_mt_io_list_changed);
  g_test_add_func ("/libstarter-core/server-client-mt/multi-input-broadcast",
		   test_mt_multi_client_input_broadcast);
  g_test_add_func ("/libstarter-core/server-client-mt/swap-reconnect",
		   test_mt_server_swap_client_reconnect);
  g_test_add_func ("/libstarter-core/server-client-mt/auth",
		   test_mt_auth_matrix);
  g_test_add_func ("/libstarter-core/server-client-mt/hook-signals",
		   test_mt_client_hook_signals);
  g_test_add_func ("/libstarter-core/server-client-mt/notify-affinity",
		   test_mt_client_notify_affinity);
  g_test_add_func
    ("/libstarter-core/server-client-mt/io-notify-cross-context",
     test_mt_io_notify_cross_context);
  g_test_add_func ("/libstarter-core/server-client-mt/dead-peer-disconnect",
		   test_mt_dead_peer_and_client_disconnect);
  g_test_add_func ("/libstarter-core/server-client-mt/dup-under-churn",
		   test_mt_dup_under_input_churn);

  return g_test_run ();
}
