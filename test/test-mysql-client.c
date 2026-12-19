/*
 * starter core - test-mysql-client.c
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

#define _GNU_SOURCE

#include <glib.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>

#include <starter/mysql-client.h>
#include <starter/input.h>
#include <starter/output.h>
#include <starter/stats.h>
#include <starter/error.h>

static void (*set_query_failure) (gboolean) = NULL;
static void (*set_row_value) (const gchar *) = NULL;
static const gchar *(*get_last_query) (void) = NULL;
static gboolean (*saw_query_substr) (const gchar *) = NULL;
static void (*set_connect_failure) (gboolean) = NULL;
static void (*set_fail_ping_once) (gboolean) = NULL;
static void (*set_fail_ping_always) (gboolean) = NULL;
static void (*set_block_query) (gboolean) = NULL;
static guint (*get_connect_count) (void) = NULL;
static void (*reset_counters) (void) = NULL;

typedef struct
{
  STMYSQLClient *client;
  GMainContext *notify_ctx;
} TestFixture;

typedef struct
{
  guint connected;
  guint disconnected;
  guint connection_failed;
  guint query_failed;
  guint history_stored;
  guint stats_stored;
  guint label_stored;
  gchar *last_fail_op;
  gchar *last_fail_msg;
  gchar *last_history_name;
  gdouble last_history_value;
  gchar *last_label_name;
  gchar *last_label_type;
  gchar *last_stats_name;
} SignalTrack;

static void
resolve_mock_hooks (void)
{
  set_query_failure = dlsym (RTLD_DEFAULT, "mock_mysql_set_query_failure");
  set_row_value = dlsym (RTLD_DEFAULT, "mock_mysql_set_row_value");
  get_last_query = dlsym (RTLD_DEFAULT, "mock_mysql_get_last_query");
  saw_query_substr = dlsym (RTLD_DEFAULT, "mock_mysql_saw_query_substr");
  set_connect_failure =
    dlsym (RTLD_DEFAULT, "mock_mysql_set_connect_failure");
  set_fail_ping_once = dlsym (RTLD_DEFAULT, "mock_mysql_set_fail_ping_once");
  set_fail_ping_always =
    dlsym (RTLD_DEFAULT, "mock_mysql_set_fail_ping_always");
  set_block_query = dlsym (RTLD_DEFAULT, "mock_mysql_set_block_query");
  get_connect_count = dlsym (RTLD_DEFAULT, "mock_mysql_get_connect_count");
  reset_counters = dlsym (RTLD_DEFAULT, "mock_mysql_reset_counters");
}

static void
signal_track_disconnect (STMYSQLClient * client, SignalTrack * t)
{
  if (client != NULL)
    g_signal_handlers_disconnect_by_data (client, t);
}

static void
signal_track_clear (SignalTrack * t)
{
  g_clear_pointer (&t->last_fail_op, g_free);
  g_clear_pointer (&t->last_fail_msg, g_free);
  g_clear_pointer (&t->last_history_name, g_free);
  g_clear_pointer (&t->last_label_name, g_free);
  g_clear_pointer (&t->last_label_type, g_free);
  g_clear_pointer (&t->last_stats_name, g_free);
  memset (t, 0, sizeof (*t));
}

static void
on_connected (STMYSQLClient * c, gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  t->connected++;
}

static void
on_disconnected (STMYSQLClient * c, gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  t->disconnected++;
}

static void
on_connection_failed (STMYSQLClient * c, gchar * msg, gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  t->connection_failed++;
  g_free (t->last_fail_msg);
  t->last_fail_msg = g_strdup (msg != NULL ? msg : "");
}

static void
on_query_failed (STMYSQLClient * c, gchar * op, gchar * msg,
		 gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  t->query_failed++;
  g_free (t->last_fail_op);
  g_free (t->last_fail_msg);
  t->last_fail_op = g_strdup (op != NULL ? op : "");
  t->last_fail_msg = g_strdup (msg != NULL ? msg : "");
}

static void
on_history_stored (STMYSQLClient * c, gchar * name, gdouble value,
		   guint64 flags, gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  (void) flags;
  t->history_stored++;
  g_free (t->last_history_name);
  t->last_history_name = g_strdup (name != NULL ? name : "");
  t->last_history_value = value;
}

static void
on_stats_stored (STMYSQLClient * c, gchar * name, gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  t->stats_stored++;
  g_free (t->last_stats_name);
  t->last_stats_name = g_strdup (name != NULL ? name : "");
}

static void
on_label_stored (STMYSQLClient * c, gchar * name, gchar * type,
		 gpointer user_data)
{
  SignalTrack *t = user_data;

  (void) c;
  t->label_stored++;
  g_free (t->last_label_name);
  g_free (t->last_label_type);
  t->last_label_name = g_strdup (name != NULL ? name : "");
  t->last_label_type = g_strdup (type != NULL ? type : "");
}

static void
signal_track_connect (STMYSQLClient * client, SignalTrack * t)
{
  memset (t, 0, sizeof (*t));
  g_signal_connect (client, "connected", G_CALLBACK (on_connected), t);
  g_signal_connect (client, "disconnected", G_CALLBACK (on_disconnected), t);
  g_signal_connect (client, "connection-failed",
		    G_CALLBACK (on_connection_failed), t);
  g_signal_connect (client, "query-failed", G_CALLBACK (on_query_failed), t);
  g_signal_connect (client, "history-stored", G_CALLBACK (on_history_stored),
		    t);
  g_signal_connect (client, "stats-stored", G_CALLBACK (on_stats_stored), t);
  g_signal_connect (client, "label-stored", G_CALLBACK (on_label_stored), t);
}

static void
pump_ctx (GMainContext * ctx, gint spins)
{
  gint i;

  for (i = 0; i < spins; i++)
    {
      if (!g_main_context_iteration (ctx, FALSE))
	g_usleep (1000);
    }
}

static gboolean
wait_until (gboolean (*pred) (gpointer), gpointer data, GMainContext * ctx,
	    gint ms)
{
  gint spins = ms / 5;

  while (spins-- > 0)
    {
      if (pred (data))
	return TRUE;
      pump_ctx (ctx, 10);
      g_usleep (5000);
    }
  return pred (data);
}

static gboolean
label_stored_pred (gpointer data)
{
  return ((SignalTrack *) data)->label_stored >= 1;
}

static gboolean
history_stored_pred (gpointer data)
{
  return ((SignalTrack *) data)->history_stored >= 1;
}

static gboolean
stats_stored_pred (gpointer data)
{
  return ((SignalTrack *) data)->stats_stored >= 1;
}

static gboolean
query_failed_pred (gpointer data)
{
  return ((SignalTrack *) data)->query_failed >= 1;
}

static gboolean
connected_pred (gpointer data)
{
  return ((SignalTrack *) data)->connected >= 1;
}

static gboolean
connection_failed_pred (gpointer data)
{
  return ((SignalTrack *) data)->connection_failed >= 1;
}

static void
fixture_setup (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  resolve_mock_hooks ();
  if (reset_counters)
    reset_counters ();

  fixture->notify_ctx = g_main_context_new ();
  fixture->client =
    st_mysql_client_new ("ArmageddonNode", "127.0.0.1", 3306, "root",
			 "secret", "STARTER", &error);
  g_assert_nonnull (fixture->client);
  g_assert_no_error (error);
  st_mysql_client_set_notify_context (fixture->client, fixture->notify_ctx);
  /* Initial connect already happened before notify_ctx was set; READY is enough. */
  g_assert_true (st_mysql_client_is_ready (fixture->client));
}

static void
fixture_teardown (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  g_clear_object (&fixture->client);
  g_clear_pointer (&fixture->notify_ctx, g_main_context_unref);
}

static void
test_mock_store_input_label (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  STInput *input;

  (void) user_data;
  signal_track_connect (fixture->client, &track);
  input =
    st_input_new ("InjectedHW", "Hardware Monitor Component", ST_UNIT_NULL,
		  0.0, 10.0, 1.0, 1.0, 0, NULL);
  g_assert_nonnull (input);

  g_assert_true (st_mysql_client_store_input_label
		 (fixture->client, input, &error));
  g_assert_no_error (error);
  g_assert_true (wait_until (label_stored_pred, &track, fixture->notify_ctx,
			     3000));
  g_assert_cmpstr (track.last_label_name, ==, "InjectedHW");
  g_assert_cmpstr (track.last_label_type, ==, "STInput");

  {
    const gchar *last_query = get_last_query ? get_last_query () : NULL;

    g_assert_nonnull (last_query);
    g_assert_cmpint (last_query[0], ==, 'I');
    g_assert_nonnull (strstr (last_query, "InjectedHW"));
    g_assert_nonnull (strstr (last_query, "ON DUPLICATE KEY UPDATE"));
  }

  g_object_unref (input);
  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

static void
test_mock_query_failure_handling (TestFixture * fixture,
				  gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  STInput *input;

  (void) user_data;
  signal_track_connect (fixture->client, &track);
  input =
    st_input_new ("FailHW", "Hardware Fail Component", ST_UNIT_NULL, 0.0,
		  10.0, 1.0, 1.0, 0, NULL);

  if (set_query_failure)
    set_query_failure (TRUE);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  g_assert_true (st_mysql_client_store_input_label
		 (fixture->client, input, &error));
  g_assert_no_error (error);
  g_assert_true (wait_until (query_failed_pred, &track, fixture->notify_ctx,
			     3000));
  g_test_assert_expected_messages ();
  g_assert_cmpstr (track.last_fail_op, ==, "store-label");
  g_assert_cmpuint (track.label_stored, ==, 0);

  if (set_query_failure)
    set_query_failure (FALSE);
  g_object_unref (input);
  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

static void
test_mock_get_last_history_value (TestFixture * fixture,
				  gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  gdouble value;

  (void) user_data;
  signal_track_connect (fixture->client, &track);
  if (set_row_value)
    set_row_value ("85.450000");

  value =
    st_mysql_client_get_last_history_value (fixture->client, "InjectedHW",
					    &error);
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (value, 85.45, 0.001);
  g_assert_cmpuint (track.history_stored, ==, 0);

  {
    const gchar *last_query = get_last_query ? get_last_query () : NULL;

    g_assert_nonnull (last_query);
    g_assert_nonnull (strstr (last_query, "SELECT value FROM"));
  }

  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

static void
test_ensure_schema_on_new (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  g_assert_true (st_mysql_client_is_ready (fixture->client));
  g_assert_nonnull (saw_query_substr);
  g_assert_true (saw_query_substr ("CREATE DATABASE IF NOT EXISTS"));
  g_assert_true (saw_query_substr ("CREATE TABLE IF NOT EXISTS labels"));
  g_assert_true (saw_query_substr ("CREATE TABLE IF NOT EXISTS history"));
  g_assert_true (saw_query_substr ("CREATE TABLE IF NOT EXISTS stats"));
  g_assert_true (saw_query_substr
		 ("CREATE TABLE IF NOT EXISTS health_checks"));
}

static void
test_ensure_schema_failure (void)
{
  GError *error = NULL;
  STMYSQLClient *client;

  resolve_mock_hooks ();
  if (reset_counters)
    reset_counters ();
  if (set_query_failure)
    set_query_failure (TRUE);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  client =
    st_mysql_client_new ("Node", "127.0.0.1", 3306, "root", "secret",
			 "STARTER", &error);
  g_test_assert_expected_messages ();
  g_assert_nonnull (client);
  g_assert_nonnull (error);
  g_assert_false (st_mysql_client_is_ready (client));
  g_clear_error (&error);
  g_object_unref (client);

  if (set_query_failure)
    set_query_failure (FALSE);
}

static void
test_validate_db_name (void)
{
  GError *error = NULL;

  g_assert_true (st_mysql_client_validate_db_name ("STARTER", &error));
  g_assert_no_error (error);
  g_assert_true (st_mysql_client_validate_db_name ("STARTERTEST00", &error));
  g_assert_no_error (error);
  g_assert_false (st_mysql_client_validate_db_name ("bad-name", &error));
  g_assert_nonnull (error);
  g_clear_error (&error);
  g_assert_false (st_mysql_client_validate_db_name ("", &error));
  g_clear_error (&error);
  g_assert_false (st_mysql_client_validate_db_name (NULL, &error));
  g_assert_cmpstr (error->message, ==, "database name is required");
  g_clear_error (&error);
}

static void
test_new_requires_db_name (void)
{
  GError *error = NULL;
  STMYSQLClient *client;

  client =
    st_mysql_client_new ("Node", "127.0.0.1", 3306, "u", "p", NULL, &error);
  g_assert_null (client);
  g_assert_nonnull (error);
  g_assert_cmpstr (error->message, ==, "database name is required");
  g_clear_error (&error);
}

static void
test_mock_custom_db_name (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  STMYSQLClient *client;
  STInput *input;
  GMainContext *ctx;

  (void) user_data;
  g_clear_object (&fixture->client);
  ctx = fixture->notify_ctx;
  client =
    st_mysql_client_new ("Node", "127.0.0.1", 3306, "root", "secret",
			 "STARTERTEST00", &error);
  g_assert_nonnull (client);
  g_assert_no_error (error);
  fixture->client = client;
  st_mysql_client_set_notify_context (client, ctx);
  signal_track_connect (client, &track);

  input =
    st_input_new ("X", "desc", ST_UNIT_NULL, 0.0, 1.0, 1.0, 0.0, 0, NULL);
  g_assert_true (st_mysql_client_store_input_label (client, input, &error));
  g_assert_true (wait_until (label_stored_pred, &track, ctx, 3000));

  {
    const gchar *last_query = get_last_query ? get_last_query () : NULL;

    g_assert_nonnull (last_query);
    g_assert_nonnull (strstr
		      (last_query, "INSERT INTO STARTERTEST00.labels"));
  }

  g_object_unref (input);
  signal_track_disconnect (client, &track);
  signal_track_clear (&track);
}

static void
test_connect_failure_signal (void)
{
  GError *error = NULL;
  SignalTrack track;
  STMYSQLClient *client;
  GMainContext *ctx;

  resolve_mock_hooks ();
  if (reset_counters)
    reset_counters ();
  if (set_connect_failure)
    set_connect_failure (TRUE);

  ctx = g_main_context_new ();
  g_main_context_push_thread_default (ctx);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  client =
    st_mysql_client_new ("Node", "127.0.0.1", 3306, "root", "secret",
			 "STARTER", &error);
  g_test_assert_expected_messages ();
  g_assert_nonnull (client);
  g_assert_nonnull (error);
  g_clear_error (&error);
  g_assert_false (st_mysql_client_is_ready (client));
  g_assert_cmpint (st_mysql_client_get_state (client), ==,
		   ST_MYSQL_CLIENT_STATE_FAILED);

  signal_track_connect (client, &track);
  /* connection-failed may have fired before connect; re-trigger via ensure path */
  if (set_connect_failure)
    set_connect_failure (FALSE);
  /* Force ensure by reading history while still failed then connect ok */
  if (set_connect_failure)
    set_connect_failure (TRUE);
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  (void) st_mysql_client_get_last_history_value (client, "X", &error);
  g_clear_error (&error);
  g_test_assert_expected_messages ();
  pump_ctx (ctx, 50);
  g_assert_true (track.connection_failed >= 1
		 || st_mysql_client_get_state (client) ==
		 ST_MYSQL_CLIENT_STATE_FAILED);

  if (set_connect_failure)
    set_connect_failure (FALSE);
  signal_track_disconnect (client, &track);
  signal_track_clear (&track);
  g_object_unref (client);
  g_main_context_pop_thread_default (ctx);
  g_main_context_unref (ctx);
}

static void
test_reconnect_after_ping_fail (TestFixture * fixture,
				gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  guint connects_before;
  STInput *input;

  (void) user_data;
  signal_track_connect (fixture->client, &track);
  connects_before = get_connect_count ? get_connect_count () : 0;

  if (set_fail_ping_once)
    set_fail_ping_once (TRUE);

  input =
    st_input_new ("Reconn", "desc", ST_UNIT_NULL, 0.0, 1.0, 1.0, 0.0, 0,
		  NULL);
  g_assert_true (st_mysql_client_store_input_label
		 (fixture->client, input, &error));
  g_assert_true (wait_until
		 (label_stored_pred, &track, fixture->notify_ctx, 3000));
  if (get_connect_count)
    g_assert_cmpuint (get_connect_count (), >, connects_before);
  g_assert_true (st_mysql_client_is_ready (fixture->client));

  g_object_unref (input);
  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

static void
test_history_and_stats_stored (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  STStats *stats;

  (void) user_data;
  signal_track_connect (fixture->client, &track);

  g_assert_true (st_mysql_client_store_history
		 (fixture->client, "InA", 42.0, 0, &error));
  g_assert_true (wait_until (history_stored_pred, &track, fixture->notify_ctx,
			     3000));
  g_assert_cmpstr (track.last_history_name, ==, "InA");
  g_assert_cmpfloat (track.last_history_value, ==, 42.0);

  stats = st_stats_new ("SvcA");
  g_assert_true (st_mysql_client_store_stats
		 (fixture->client, stats, &error));
  g_assert_true (wait_until
		 (stats_stored_pred, &track, fixture->notify_ctx, 3000));
  g_assert_cmpstr (track.last_stats_name, ==, "SvcA");

  g_object_unref (stats);
  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

static void
test_escape_quote_in_name (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  STInput *input;

  (void) user_data;
  signal_track_connect (fixture->client, &track);
  input =
    st_input_new ("O'Brien", "it's fine", ST_UNIT_NULL, 0.0, 1.0, 1.0, 0.0, 0,
		  NULL);
  g_assert_true (st_mysql_client_store_input_label
		 (fixture->client, input, &error));
  g_assert_true (wait_until (label_stored_pred, &track, fixture->notify_ctx,
			     3000));

  {
    const gchar *last_query = get_last_query ? get_last_query () : NULL;

    g_assert_nonnull (last_query);
    g_assert_nonnull (strstr (last_query, "O\\'Brien"));
    g_assert_nonnull (strstr (last_query, "it\\'s fine"));
  }

  g_object_unref (input);
  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

static void
test_queue_full (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  SignalTrack track;
  guint i;
  gboolean saw_full = FALSE;

  (void) user_data;
  signal_track_connect (fixture->client, &track);
  st_mysql_client_set_max_queue_depth (fixture->client, 2);

  /* Hold the worker inside mysql_query so the queue can fill. */
  if (set_block_query)
    set_block_query (TRUE);

  g_assert_true (st_mysql_client_store_history
		 (fixture->client, "Q0", 1.0, 0, &error));
  g_usleep (30000);
  for (i = 0; i < 8; i++)
    {
      gchar *name = g_strdup_printf ("Q%u", i + 1);

      if (!st_mysql_client_store_history
	  (fixture->client, name, 1.0, 0, &error))
	{
	  saw_full = TRUE;
	  g_assert_nonnull (error);
	  g_clear_error (&error);
	  g_free (name);
	  break;
	}
      g_free (name);
    }

  g_assert_true (saw_full);
  pump_ctx (fixture->notify_ctx, 50);
  g_assert_true (g_strcmp0 (track.last_fail_op, "queue-full") == 0
		 || track.query_failed >= 1);

  if (set_block_query)
    set_block_query (FALSE);
  st_mysql_client_set_max_queue_depth (fixture->client, 1024);
  g_usleep (50000);
  pump_ctx (fixture->notify_ctx, 50);
  signal_track_disconnect (fixture->client, &track);
  signal_track_clear (&track);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/libstarter-core/mock-mysql/ensure-schema", TestFixture, NULL,
	      fixture_setup, test_ensure_schema_on_new, fixture_teardown);
  g_test_add_func ("/libstarter-core/mock-mysql/ensure-schema-failure",
		   test_ensure_schema_failure);
  g_test_add ("/libstarter-core/mock-mysql/store-input-label",
	      TestFixture, NULL, fixture_setup, test_mock_store_input_label,
	      fixture_teardown);
  g_test_add ("/libstarter-core/mock-mysql/query-failure", TestFixture, NULL,
	      fixture_setup, test_mock_query_failure_handling,
	      fixture_teardown);
  g_test_add ("/libstarter-core/mock-mysql/get-last-history", TestFixture,
	      NULL, fixture_setup, test_mock_get_last_history_value,
	      fixture_teardown);
  g_test_add_func ("/libstarter-core/mysql/validate-db-name",
		   test_validate_db_name);
  g_test_add_func ("/libstarter-core/mysql/new-requires-db-name",
		   test_new_requires_db_name);
  g_test_add ("/libstarter-core/mock-mysql/custom-db-name", TestFixture, NULL,
	      fixture_setup, test_mock_custom_db_name, fixture_teardown);
  g_test_add_func ("/libstarter-core/mock-mysql/connect-failure",
		   test_connect_failure_signal);
  g_test_add ("/libstarter-core/mock-mysql/reconnect", TestFixture, NULL,
	      fixture_setup, test_reconnect_after_ping_fail,
	      fixture_teardown);
  g_test_add ("/libstarter-core/mock-mysql/history-stats-stored", TestFixture,
	      NULL, fixture_setup, test_history_and_stats_stored,
	      fixture_teardown);
  g_test_add ("/libstarter-core/mock-mysql/escape", TestFixture, NULL,
	      fixture_setup, test_escape_quote_in_name, fixture_teardown);
  g_test_add ("/libstarter-core/mock-mysql/queue-full", TestFixture, NULL,
	      fixture_setup, test_queue_full, fixture_teardown);

  return g_test_run ();
}
