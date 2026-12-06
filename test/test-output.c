/*
 * starter core - test-output.c
 *
 * Authored by Gemini AI (Google) as a collaborative engineering effort.
 * * CRITICAL LIMITATION: Only this specific file is dedicated to the public
 * domain under the terms of the Creative Commons Zero (CC0 1.0 Universal) license.
 */

#include <string.h>
#include <glib.h>
#include <gio/gio.h>
#include <math.h>
#include <starter/output.h>
#include <starter/error.h>
#include "test-io-notify.h"

typedef struct
{
  STOutput *output;
  IoNotifyTracker tracker;
} TestFixture;

static void
fixture_setup (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  fixture->output =
    st_output_new ("test-relay", "Mock Relay Output Control", ST_UNIT_NULL,
		   0.0, 250.0, 1.0, 0.0, 0, &error);
  g_assert_no_error (error);
  g_assert_nonnull (fixture->output);
  memset (&fixture->tracker, 0, sizeof (fixture->tracker));
  g_signal_connect (fixture->output, "notify",
		    G_CALLBACK (io_notify_tracker_on_notify),
		    &fixture->tracker);
}

static void
fixture_teardown (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  io_notify_tracker_clear (&fixture->tracker);
  g_clear_object (&fixture->output);
}

static void
test_output_initialization (TestFixture * fixture, gconstpointer user_data)
{
  gchar *name = st_output_dup_name (fixture->output);
  gchar *descr = st_output_dup_description (fixture->output);

  (void) user_data;
  g_assert_cmpstr (name, ==, "test-relay");
  g_assert_cmpstr (descr, ==, "Mock Relay Output Control");
  g_free (name);
  g_free (descr);
  g_assert_cmpfloat_with_epsilon (st_output_get_min (fixture->output), 0.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_output_get_max (fixture->output), 250.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_output_get_step (fixture->output), 1.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 0.0,
				  1e-9);
  g_assert_cmpuint (st_output_get_flags (fixture->output), ==, 0);
}

static void
test_output_set_value_boundaries (TestFixture * fixture,
				  gconstpointer user_data)
{
  GError *error = NULL;
  gboolean success;

  (void) user_data;
  success = st_output_set_val (fixture->output, 50.0, &error);
  g_assert_true (success);
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 50.0,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 1);

  success = st_output_set_val (fixture->output, 255.0, &error);
  g_assert_false (success);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 50.0,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 1);

  /* Snap changes stored val → notify */
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  success = st_output_set_val (fixture->output, 50.5, &error);
  g_test_assert_expected_messages ();
  g_assert_true (success);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 51.0,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 2);
}

static void
test_output_step_and_precision (TestFixture * fixture,
				gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_output_set_step (fixture->output, 0.5, &error));
  g_assert_no_error (error);
  g_assert_true (st_output_set_val (fixture->output, 5.5, &error));
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_assert_true (st_output_set_step (fixture->output, 2.0, &error));
  g_test_assert_expected_messages ();
  g_assert_cmpfloat_with_epsilon (st_output_get_step (fixture->output), 2.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 6.0,
				  1e-9);
}

static void
test_output_no_redundant_signals (TestFixture * fixture,
				  gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  st_output_set_val (fixture->output, 0.0, &error);
  g_assert_no_error (error);
  g_assert_true (st_output_set_name (fixture->output, "test-relay", &error));
  g_assert_true (st_output_set_description (fixture->output,
					    "Mock Relay Output Control",
					    &error));
  g_assert_true (st_output_set_unit (fixture->output, ST_UNIT_NULL, &error));
  g_assert_true (st_output_set_flags (fixture->output, 0, &error));
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.name_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.description_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.unit_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.flags_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.notify_count, ==, 0);
}

static void
test_output_snap_noop_no_notify (TestFixture * fixture,
				 gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_output_set_val (fixture->output, 51.0, &error));
  fixture->tracker.notify_count = 0;
  fixture->tracker.val_notify_count = 0;

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_assert_true (st_output_set_val (fixture->output, 50.6, &error));
  g_test_assert_expected_messages ();
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 51.0,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 0);
}

static void
test_output_set_val_edges (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  guint before;

  (void) user_data;
  g_assert_true (st_output_set_val (fixture->output, 0.0, &error));
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 0.0,
				  1e-9);
  g_assert_true (st_output_set_val (fixture->output, 250.0, &error));
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 250.0,
				  1e-9);

  before = fixture->tracker.val_notify_count;
  g_assert_false (st_output_set_val (fixture->output, -1.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output), 250.0,
				  1e-9);
  g_assert_cmpuint (fixture->tracker.val_notify_count, ==, before);
}

static void
test_output_set_min_max (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_output_set_val (fixture->output, 25.0, &error));
  g_assert_true (st_output_set_min (fixture->output, 10.0, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (st_output_get_min (fixture->output), 10.0,
				  1e-9);
  g_assert_cmpuint (fixture->tracker.min_notify_count, ==, 1);

  g_assert_true (st_output_set_max (fixture->output, 50.0, &error));
  g_assert_cmpfloat_with_epsilon (st_output_get_max (fixture->output), 50.0,
				  1e-9);
  g_assert_cmpuint (fixture->tracker.max_notify_count, ==, 1);

  g_assert_false (st_output_set_min (fixture->output, 30.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_output_get_min (fixture->output), 10.0,
				  1e-9);

  g_assert_false (st_output_set_max (fixture->output, 20.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_output_get_max (fixture->output), 50.0,
				  1e-9);
}

typedef struct
{
  STOutput *output;
  gdouble expect_min;
  gdouble expect_max;
  gdouble expect_step;
  gdouble expect_val;
  guint hits;
  gboolean batch_ok;
} StepBatchCtx;

static void
on_step_batch_notify (GObject * obj, GParamSpec * pspec, gpointer user_data)
{
  StepBatchCtx *ctx = user_data;

  (void) obj;
  (void) pspec;
  ctx->hits++;
  if (ctx->hits == 1)
    {
      ctx->batch_ok =
	(fabs (st_output_get_min (ctx->output) - ctx->expect_min) < 1e-9)
	&& (fabs (st_output_get_max (ctx->output) - ctx->expect_max) < 1e-9)
	&& (fabs (st_output_get_step (ctx->output) - ctx->expect_step) < 1e-9)
	&& (fabs (st_output_get_val (ctx->output) - ctx->expect_val) < 1e-9);
    }
}

static void
test_output_set_step_batch (TestFixture * fixture, gconstpointer user_data)
{
  StepBatchCtx ctx = { 0 };
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_output_set_val (fixture->output, 25.0, &error));
  g_signal_handlers_disconnect_by_data (fixture->output, &fixture->tracker);
  ctx.output = fixture->output;
  ctx.expect_min = 0.0;
  ctx.expect_max = 249.0;	/* 250 snapped to step 3 */
  ctx.expect_step = 3.0;
  ctx.expect_val = 24.0;
  g_signal_connect (fixture->output, "notify",
		    G_CALLBACK (on_step_batch_notify), &ctx);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_assert_true (st_output_set_step (fixture->output, 3.0, &error));
  g_test_assert_expected_messages ();
  g_assert_no_error (error);
  g_assert_cmpuint (ctx.hits, >=, 2);
  g_assert_true (ctx.batch_ok);
}

static void
test_output_set_step_reject (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  gdouble step_before;

  (void) user_data;
  step_before = st_output_get_step (fixture->output);
  g_assert_false (st_output_set_step (fixture->output, 0.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_output_get_step (fixture->output),
				  step_before, 1e-9);
  g_assert_cmpuint (fixture->tracker.step_notify_count, ==, 0);
}

static void
test_output_metadata_notify (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_output_set_name (fixture->output, "renamed", &error));
  g_assert_cmpuint (fixture->tracker.name_notify_count, ==, 1);
  g_assert_true (st_output_set_description (fixture->output, "other",
					    &error));
  g_assert_cmpuint (fixture->tracker.description_notify_count, ==, 1);
  g_assert_true (st_output_set_unit (fixture->output, ST_UNIT_ONOFF, &error));
  g_assert_cmpuint (fixture->tracker.unit_notify_count, ==, 1);
  g_assert_true (st_output_set_flags (fixture->output, ST_IO_FLAG_NO_HISTORY,
				      &error));
  g_assert_cmpuint (fixture->tracker.flags_notify_count, ==, 1);
  g_assert_cmpuint (st_output_get_flags (fixture->output), ==,
		    ST_IO_FLAG_NO_HISTORY);
}

static void
test_output_bad_new (void)
{
  GError *error = NULL;
  STOutput *out;

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  out = st_output_new (NULL, "x", ST_UNIT_NULL, 0, 1, 1, 0, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (out);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  out = st_output_new ("", "x", ST_UNIT_NULL, 0, 1, 1, 0, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (out);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  out = st_output_new ("x", "d", ST_UNIT_NULL, 0, 1, 0, 0, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (out);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  out = st_output_new ("x", "d", ST_UNIT_NULL, 10, 0, 1, 5, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (out);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  out = st_output_new ("x", "d", ST_UNIT_NULL, 0, 1, 1, 50, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (out);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
}

static void
test_output_new_snaps_with_warning (void)
{
  GError *error = NULL;
  STOutput *out;

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  out = st_output_new ("snap", "d", ST_UNIT_NULL, 0, 10, 1, 2.4, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_no_error (error);
  g_assert_nonnull (out);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (out), 2.0, 1e-9);
  g_object_unref (out);
}

static void
test_output_dup (void)
{
  GError *error = NULL;
  STOutput *out;
  STOutput *copy;
  GMainContext *ctx;
  GMainContext *ctx_copy;
  gchar *name;

  ctx = g_main_context_new ();
  g_main_context_push_thread_default (ctx);
  out = st_output_new ("dup", "desc", ST_UNIT_ONOFF, 0, 10, 1, 5,
		       ST_IO_FLAG_NO_HISTORY, &error);
  g_assert_no_error (error);
  st_output_set_notify_context (out, ctx);
  g_main_context_pop_thread_default (ctx);

  copy = st_output_dup (out);
  g_assert_nonnull (copy);
  name = st_output_dup_name (copy);
  g_assert_cmpstr (name, ==, "dup");
  g_free (name);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (copy), 5.0, 1e-9);
  g_assert_cmpuint (st_output_get_flags (copy), ==, ST_IO_FLAG_NO_HISTORY);
  g_assert_cmpint (st_output_get_unit (copy), ==, ST_UNIT_ONOFF);

  ctx_copy = st_output_get_notify_context (copy);
  g_assert_true (ctx_copy == ctx);
  g_main_context_unref (ctx_copy);

  g_assert_true (st_output_set_val (copy, 6.0, &error));
  g_assert_cmpfloat_with_epsilon (st_output_get_val (out), 5.0, 1e-9);

  g_object_unref (copy);
  g_object_unref (out);
  g_main_context_unref (ctx);
}

static gboolean
output_set_val_gobject (GObject * obj, gdouble val, GError ** error)
{
  return st_output_set_val (ST_OUTPUT (obj), val, error);
}

static void
on_val_reenter (GObject * obj, GParamSpec * pspec, gpointer user_data)
{
  STOutput *out = ST_OUTPUT (obj);
  guint *hits = user_data;

  (void) pspec;
  (*hits)++;
  g_assert_cmpfloat (st_output_get_val (out), ==, 30.0);
  g_assert_true (st_output_set_flags (out, 1, NULL));
}

static void
test_output_reentrancy (TestFixture * fixture, gconstpointer user_data)
{
  guint hits = 0;
  GError *error = NULL;

  (void) user_data;
  g_signal_handlers_disconnect_by_data (fixture->output, &fixture->tracker);
  g_signal_connect (fixture->output, "notify::val",
		    G_CALLBACK (on_val_reenter), &hits);
  g_assert_true (st_output_set_val (fixture->output, 30.0, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (hits, ==, 1);
  g_assert_cmpuint (st_output_get_flags (fixture->output), ==, 1);
}

static void
test_output_notify_affinity (void)
{
  IoAffinityJob job = { 0 };
  GError *error = NULL;
  GThread *writer;
  GMainContext *ctx;

  ctx = g_main_context_new ();
  g_main_context_push_thread_default (ctx);

  job.affinity = ctx;
  job.loop = g_main_loop_new (ctx, FALSE);
  job.set_val = 40.0;
  job.set_val_fn = output_set_val_gobject;
  job.object =
    G_OBJECT (st_output_new ("aff", "a", ST_UNIT_NULL, 0, 100, 1, 0, 0,
			     &error));
  g_assert_no_error (error);
  st_output_set_notify_context (ST_OUTPUT (job.object), ctx);
  g_signal_connect (job.object, "notify::val",
		    G_CALLBACK (io_affinity_on_notify), &job);

  writer = g_thread_new ("io-writer", io_affinity_writer_fn, &job);
  g_main_loop_run (job.loop);
  g_thread_join (writer);

  g_assert_cmpuint (job.notifies, ==, 1);
  g_assert_true (job.handler_thread == g_thread_self ());
  g_assert_cmpfloat (st_output_get_val (ST_OUTPUT (job.object)), ==, 40.0);

  g_object_unref (job.object);
  g_main_loop_unref (job.loop);
  g_main_context_pop_thread_default (ctx);
  g_main_context_unref (ctx);
}

static void
test_output_notify_idle_coalesce (void)
{
  GMainContext *affinity;
  GError *error = NULL;
  STOutput *out;
  IoNotifyTracker tracker;
  guint i;

  memset (&tracker, 0, sizeof (tracker));
  affinity = g_main_context_new ();
  g_main_context_push_thread_default (affinity);
  out = st_output_new ("c", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);
  st_output_set_notify_context (out, affinity);
  g_signal_connect (out, "notify", G_CALLBACK (io_notify_tracker_on_notify),
		    &tracker);
  g_main_context_pop_thread_default (affinity);

  for (i = 1; i <= 10; i++)
    g_assert_true (st_output_set_val (out, (gdouble) i, &error));

  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  while (g_main_context_pending (affinity))
    g_main_context_iteration (affinity, FALSE);

  g_assert_cmpuint (tracker.val_notify_count, ==, 1);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (out), 10.0, 1e-9);

  io_notify_tracker_clear (&tracker);
  g_object_unref (out);
  g_main_context_unref (affinity);
}

static void
test_output_set_notify_context_pending (void)
{
  GMainContext *old_ctx;
  GMainContext *new_ctx;
  GError *error = NULL;
  STOutput *out;
  IoNotifyTracker tracker;

  memset (&tracker, 0, sizeof (tracker));
  old_ctx = g_main_context_new ();
  new_ctx = g_main_context_new ();

  g_main_context_push_thread_default (old_ctx);
  out = st_output_new ("ctx", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);
  st_output_set_notify_context (out, old_ctx);
  g_signal_connect (out, "notify::val",
		    G_CALLBACK (io_notify_tracker_on_notify), &tracker);
  g_main_context_pop_thread_default (old_ctx);

  g_assert_true (st_output_set_val (out, 7.0, &error));
  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  st_output_set_notify_context (out, new_ctx);

  while (g_main_context_pending (old_ctx))
    g_main_context_iteration (old_ctx, FALSE);
  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  while (g_main_context_pending (new_ctx))
    g_main_context_iteration (new_ctx, FALSE);
  g_assert_cmpuint (tracker.val_notify_count, ==, 1);
  g_assert_cmpfloat_with_epsilon (st_output_get_val (out), 7.0, 1e-9);

  io_notify_tracker_clear (&tracker);
  g_object_unref (out);
  g_main_context_unref (old_ctx);
  g_main_context_unref (new_ctx);
}

static void
test_output_dispose_drops_pending (void)
{
  GMainContext *affinity;
  GError *error = NULL;
  STOutput *out;
  IoNotifyTracker tracker;

  memset (&tracker, 0, sizeof (tracker));
  affinity = g_main_context_new ();
  g_main_context_push_thread_default (affinity);
  out = st_output_new ("disp", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);
  st_output_set_notify_context (out, affinity);
  g_signal_connect (out, "notify", G_CALLBACK (io_notify_tracker_on_notify),
		    &tracker);
  g_main_context_pop_thread_default (affinity);

  g_assert_true (st_output_set_val (out, 9.0, &error));
  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  g_object_run_dispose (G_OBJECT (out));

  while (g_main_context_pending (affinity))
    g_main_context_iteration (affinity, FALSE);

  g_assert_cmpuint (tracker.val_notify_count, ==, 0);
  g_assert_cmpuint (tracker.notify_count, ==, 0);

  io_notify_tracker_clear (&tracker);
  g_object_unref (out);
  g_main_context_unref (affinity);
}

typedef struct
{
  STOutput *output;
  volatile gboolean stop;
} ConcurrentJob;

static gpointer
concurrent_writer_fn (gpointer data)
{
  ConcurrentJob *job = data;
  GError *error = NULL;
  gdouble v = 0;

  while (!job->stop)
    {
      v = (v >= 100.0) ? 0.0 : v + 1.0;
      st_output_set_val (job->output, v, &error);
      g_clear_error (&error);
    }
  return NULL;
}

static gpointer
concurrent_reader_fn (gpointer data)
{
  ConcurrentJob *job = data;

  while (!job->stop)
    {
      gchar *name;
      (void) st_output_get_val (job->output);
      name = st_output_dup_name (job->output);
      g_free (name);
    }
  return NULL;
}

static void
test_output_concurrent_readers_writer (void)
{
  GError *error = NULL;
  ConcurrentJob job = { 0 };
  GThread *writer;
  GThread *r1;
  GThread *r2;

  job.output =
    st_output_new ("conc", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);

  writer = g_thread_new ("w", concurrent_writer_fn, &job);
  r1 = g_thread_new ("r1", concurrent_reader_fn, &job);
  r2 = g_thread_new ("r2", concurrent_reader_fn, &job);

  g_usleep (80000);
  job.stop = TRUE;
  g_thread_join (writer);
  g_thread_join (r1);
  g_thread_join (r2);

  g_assert_cmpfloat (st_output_get_val (job.output), >=, 0.0);
  g_assert_cmpfloat (st_output_get_val (job.output), <=, 100.0);
  g_object_unref (job.output);
}

static void
test_output_gobject_roundtrip (TestFixture * fixture, gconstpointer user_data)
{
  gchar *name = NULL;
  gdouble min = 0, max = 0, step = 0, val = 0;
  guint64 flags = 0;

  (void) user_data;
  /* Raise val before raising min (min must stay <= val). */
  g_object_set (fixture->output, "val", 10.0, NULL);
  g_object_set (fixture->output, "name", "via-gobject", NULL);
  g_object_set (fixture->output, "min", 1.0, NULL);
  g_object_set (fixture->output, "max", 90.0, NULL);
  g_object_set (fixture->output, "step", 1.0, NULL);
  g_object_set (fixture->output, "flags", (guint64) ST_IO_FLAG_NO_HISTORY,
		NULL);

  g_object_get (fixture->output,
		"name", &name,
		"min", &min,
		"max", &max,
		"step", &step, "val", &val, "flags", &flags, NULL);

  g_assert_cmpstr (name, ==, "via-gobject");
  g_free (name);
  g_assert_cmpfloat_with_epsilon (min, 1.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (max, 90.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (step, 1.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (val, 10.0, 1e-9);
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_NO_HISTORY);
  g_assert_cmpstr (st_output_get_name (fixture->output), ==, "via-gobject");
}

static void
test_output_gobject_set_silent_fail (TestFixture * fixture,
				     gconstpointer user_data)
{
  gdouble val_before;

  (void) user_data;
  val_before = st_output_get_val (fixture->output);
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  g_object_set (fixture->output, "val", 999.0, NULL);
  g_test_assert_expected_messages ();
  g_assert_cmpfloat_with_epsilon (st_output_get_val (fixture->output),
				  val_before, 1e-9);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/libstarter-core/output/initialization", TestFixture, NULL,
	      fixture_setup, test_output_initialization, fixture_teardown);
  g_test_add ("/libstarter-core/output/set-value-boundaries", TestFixture,
	      NULL, fixture_setup, test_output_set_value_boundaries,
	      fixture_teardown);
  g_test_add ("/libstarter-core/output/set-val-edges", TestFixture, NULL,
	      fixture_setup, test_output_set_val_edges, fixture_teardown);
  g_test_add ("/libstarter-core/output/set-min-max", TestFixture, NULL,
	      fixture_setup, test_output_set_min_max, fixture_teardown);
  g_test_add ("/libstarter-core/output/step-and-precision", TestFixture, NULL,
	      fixture_setup, test_output_step_and_precision,
	      fixture_teardown);
  g_test_add ("/libstarter-core/output/set-step-batch", TestFixture, NULL,
	      fixture_setup, test_output_set_step_batch, fixture_teardown);
  g_test_add ("/libstarter-core/output/set-step-reject", TestFixture, NULL,
	      fixture_setup, test_output_set_step_reject, fixture_teardown);
  g_test_add ("/libstarter-core/output/snap-noop-no-notify", TestFixture,
	      NULL, fixture_setup, test_output_snap_noop_no_notify,
	      fixture_teardown);
  g_test_add ("/libstarter-core/output/no-redundant-signals", TestFixture,
	      NULL, fixture_setup, test_output_no_redundant_signals,
	      fixture_teardown);
  g_test_add ("/libstarter-core/output/metadata-notify", TestFixture, NULL,
	      fixture_setup, test_output_metadata_notify, fixture_teardown);
  g_test_add ("/libstarter-core/output/reentrancy", TestFixture, NULL,
	      fixture_setup, test_output_reentrancy, fixture_teardown);
  g_test_add ("/libstarter-core/output/gobject-roundtrip", TestFixture, NULL,
	      fixture_setup, test_output_gobject_roundtrip, fixture_teardown);
  g_test_add ("/libstarter-core/output/gobject-set-silent-fail", TestFixture,
	      NULL, fixture_setup, test_output_gobject_set_silent_fail,
	      fixture_teardown);
  g_test_add_func ("/libstarter-core/output/bad-new", test_output_bad_new);
  g_test_add_func ("/libstarter-core/output/new-snaps-with-warning",
		   test_output_new_snaps_with_warning);
  g_test_add_func ("/libstarter-core/output/dup", test_output_dup);
  g_test_add_func ("/libstarter-core/output/notify-affinity",
		   test_output_notify_affinity);
  g_test_add_func ("/libstarter-core/output/notify-idle-coalesce",
		   test_output_notify_idle_coalesce);
  g_test_add_func ("/libstarter-core/output/set-notify-context-pending",
		   test_output_set_notify_context_pending);
  g_test_add_func ("/libstarter-core/output/dispose-drops-pending",
		   test_output_dispose_drops_pending);
  g_test_add_func ("/libstarter-core/output/concurrent-readers-writer",
		   test_output_concurrent_readers_writer);

  return g_test_run ();
}
