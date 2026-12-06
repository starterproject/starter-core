/*
 * starter core - test-input.c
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

#include <string.h>
#include <glib.h>
#include <gio/gio.h>
#include <math.h>
#include <starter/input.h>
#include <starter/error.h>
#include "test-io-notify.h"

typedef struct
{
  STInput *input;
  IoNotifyTracker tracker;
} TestFixture;

static void
fixture_setup (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  fixture->input =
    st_input_new ("test-sensor", "Mock Temperature Sensor", ST_UNIT_NULL,
		  0.0, 100.0, 0.5, 25.0, 0, &error);
  g_assert_no_error (error);
  g_assert_nonnull (fixture->input);

  memset (&fixture->tracker, 0, sizeof (fixture->tracker));
  g_signal_connect (fixture->input, "notify",
		    G_CALLBACK (io_notify_tracker_on_notify),
		    &fixture->tracker);
}

static void
fixture_teardown (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  io_notify_tracker_clear (&fixture->tracker);
  g_clear_object (&fixture->input);
}

static void
test_input_initialization (TestFixture * fixture, gconstpointer user_data)
{
  gchar *name;
  gchar *descr;

  (void) user_data;
  name = st_input_dup_name (fixture->input);
  descr = st_input_dup_description (fixture->input);
  g_assert_cmpstr (name, ==, "test-sensor");
  g_assert_cmpstr (descr, ==, "Mock Temperature Sensor");
  g_free (name);
  g_free (descr);
  g_assert_cmpfloat_with_epsilon (st_input_get_min (fixture->input), 0.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_input_get_max (fixture->input), 100.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_input_get_step (fixture->input), 0.5,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 25.0,
				  1e-9);
  g_assert_cmpuint (st_input_get_flags (fixture->input), ==, 0);
}

static void
test_input_set_value_boundaries (TestFixture * fixture,
				 gconstpointer user_data)
{
  GError *error = NULL;
  gboolean success;

  (void) user_data;
  success = st_input_set_val (fixture->input, 26.5, &error);
  g_assert_true (success);
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 26.5,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 1);
  g_assert_cmpint (fixture->tracker.notify_count, >=, 1);

  success = st_input_set_val (fixture->input, 105.0, &error);
  g_assert_false (success);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 26.5,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 1);

  /* Snap changes stored val → notify */
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  success = st_input_set_val (fixture->input, 27.3, &error);
  g_test_assert_expected_messages ();
  g_assert_true (success);
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 27.5,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 2);
}

static void
test_input_step_and_precision (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  gboolean success;

  (void) user_data;
  success = st_input_set_step (fixture->input, 0.1, &error);
  g_assert_true (success);
  g_assert_no_error (error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  success = st_input_set_step (fixture->input, 3.0, &error);
  g_test_assert_expected_messages ();
  g_assert_true (success);
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (st_input_get_step (fixture->input), 3.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 24.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_input_get_max (fixture->input), 99.0,
				  1e-9);
}

static void
test_input_no_redundant_signals (TestFixture * fixture,
				 gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  st_input_set_val (fixture->input, 25.0, &error);
  g_assert_no_error (error);
  g_assert_true (st_input_set_name (fixture->input, "test-sensor", &error));
  g_assert_true (st_input_set_description (fixture->input,
					   "Mock Temperature Sensor",
					   &error));
  g_assert_true (st_input_set_unit (fixture->input, ST_UNIT_NULL, &error));
  g_assert_true (st_input_set_flags (fixture->input, 0, &error));
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.name_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.description_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.unit_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.flags_notify_count, ==, 0);
  g_assert_cmpint (fixture->tracker.notify_count, ==, 0);
}

static void
test_input_snap_noop_no_notify (TestFixture * fixture,
				gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  /* 26.3 snaps to 26.5 but current is 25.0 → change + notify happens first */
  g_assert_true (st_input_set_val (fixture->input, 26.5, &error));
  fixture->tracker.notify_count = 0;
  fixture->tracker.val_notify_count = 0;

  /* Request that snaps to the already-stored value → no notify */
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_assert_true (st_input_set_val (fixture->input, 26.4, &error));
  g_test_assert_expected_messages ();
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 26.5,
				  1e-9);
  g_assert_cmpint (fixture->tracker.val_notify_count, ==, 0);
}

static void
test_input_set_val_edges (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  guint before;

  (void) user_data;
  g_assert_true (st_input_set_val (fixture->input, 0.0, &error));
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 0.0,
				  1e-9);
  g_assert_true (st_input_set_val (fixture->input, 100.0, &error));
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 100.0,
				  1e-9);

  before = fixture->tracker.val_notify_count;
  g_assert_false (st_input_set_val (fixture->input, -0.5, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input), 100.0,
				  1e-9);
  g_assert_cmpuint (fixture->tracker.val_notify_count, ==, before);
}

static void
test_input_set_min_max (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_input_set_min (fixture->input, 10.0, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat_with_epsilon (st_input_get_min (fixture->input), 10.0,
				  1e-9);
  g_assert_cmpuint (fixture->tracker.min_notify_count, ==, 1);

  g_assert_true (st_input_set_max (fixture->input, 50.0, &error));
  g_assert_cmpfloat_with_epsilon (st_input_get_max (fixture->input), 50.0,
				  1e-9);
  g_assert_cmpuint (fixture->tracker.max_notify_count, ==, 1);

  g_assert_false (st_input_set_min (fixture->input, 30.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_input_get_min (fixture->input), 10.0,
				  1e-9);

  g_assert_false (st_input_set_max (fixture->input, 20.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_input_get_max (fixture->input), 50.0,
				  1e-9);
}

typedef struct
{
  STInput *input;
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
	(fabs (st_input_get_min (ctx->input) - ctx->expect_min) < 1e-9)
	&& (fabs (st_input_get_max (ctx->input) - ctx->expect_max) < 1e-9)
	&& (fabs (st_input_get_step (ctx->input) - ctx->expect_step) < 1e-9)
	&& (fabs (st_input_get_val (ctx->input) - ctx->expect_val) < 1e-9);
    }
}

static void
test_input_set_step_batch (TestFixture * fixture, gconstpointer user_data)
{
  StepBatchCtx ctx = { 0 };
  GError *error = NULL;

  (void) user_data;
  g_signal_handlers_disconnect_by_data (fixture->input, &fixture->tracker);
  ctx.input = fixture->input;
  ctx.expect_min = 0.0;
  ctx.expect_max = 99.0;
  ctx.expect_step = 3.0;
  ctx.expect_val = 24.0;
  g_signal_connect (fixture->input, "notify",
		    G_CALLBACK (on_step_batch_notify), &ctx);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  g_assert_true (st_input_set_step (fixture->input, 3.0, &error));
  g_test_assert_expected_messages ();
  g_assert_no_error (error);
  g_assert_cmpuint (ctx.hits, >=, 2);
  g_assert_true (ctx.batch_ok);
}

static void
test_input_set_step_reject (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;
  gdouble step_before;

  (void) user_data;
  step_before = st_input_get_step (fixture->input);
  g_assert_false (st_input_set_step (fixture->input, 0.0, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
  g_assert_cmpfloat_with_epsilon (st_input_get_step (fixture->input),
				  step_before, 1e-9);
  g_assert_cmpuint (fixture->tracker.step_notify_count, ==, 0);
}

static void
test_input_metadata_notify (TestFixture * fixture, gconstpointer user_data)
{
  GError *error = NULL;

  (void) user_data;
  g_assert_true (st_input_set_name (fixture->input, "renamed", &error));
  g_assert_cmpuint (fixture->tracker.name_notify_count, ==, 1);
  g_assert_true (st_input_set_description (fixture->input, "other", &error));
  g_assert_cmpuint (fixture->tracker.description_notify_count, ==, 1);
  g_assert_true (st_input_set_unit (fixture->input, ST_UNIT_CELSIUS, &error));
  g_assert_cmpuint (fixture->tracker.unit_notify_count, ==, 1);
  g_assert_true (st_input_set_flags (fixture->input, ST_IO_FLAG_NO_HISTORY,
				     &error));
  g_assert_cmpuint (fixture->tracker.flags_notify_count, ==, 1);
  g_assert_cmpuint (st_input_get_flags (fixture->input), ==,
		    ST_IO_FLAG_NO_HISTORY);
}

static void
test_input_bad_new (void)
{
  GError *error = NULL;
  STInput *in;

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  in = st_input_new (NULL, "x", ST_UNIT_NULL, 0, 1, 1, 0, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (in);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  in = st_input_new ("", "x", ST_UNIT_NULL, 0, 1, 1, 0, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (in);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  in = st_input_new ("x", "d", ST_UNIT_NULL, 0, 1, 0, 0, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (in);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  in = st_input_new ("x", "d", ST_UNIT_NULL, 10, 0, 1, 5, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (in);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  in = st_input_new ("x", "d", ST_UNIT_NULL, 0, 1, 1, 50, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_null (in);
  g_assert_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE);
  g_clear_error (&error);
}

static void
test_input_new_snaps_with_warning (void)
{
  GError *error = NULL;
  STInput *in;

  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_WARNING,
			 "*to match step*");
  in = st_input_new ("snap", "d", ST_UNIT_NULL, 0, 10, 1, 2.4, 0, &error);
  g_test_assert_expected_messages ();
  g_assert_no_error (error);
  g_assert_nonnull (in);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (in), 2.0, 1e-9);
  g_object_unref (in);
}

static void
test_input_dup (void)
{
  GError *error = NULL;
  STInput *in;
  STInput *copy;
  GMainContext *ctx;
  GMainContext *ctx_copy;
  gchar *name;

  ctx = g_main_context_new ();
  g_main_context_push_thread_default (ctx);
  in = st_input_new ("dup", "desc", ST_UNIT_CELSIUS, 0, 10, 1, 5,
		     ST_IO_FLAG_NO_HISTORY, &error);
  g_assert_no_error (error);
  st_input_set_notify_context (in, ctx);
  g_main_context_pop_thread_default (ctx);

  copy = st_input_dup (in);
  g_assert_nonnull (copy);
  name = st_input_dup_name (copy);
  g_assert_cmpstr (name, ==, "dup");
  g_free (name);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (copy), 5.0, 1e-9);
  g_assert_cmpuint (st_input_get_flags (copy), ==, ST_IO_FLAG_NO_HISTORY);
  g_assert_cmpint (st_input_get_unit (copy), ==, ST_UNIT_CELSIUS);

  ctx_copy = st_input_get_notify_context (copy);
  g_assert_true (ctx_copy == ctx);
  g_main_context_unref (ctx_copy);

  g_assert_true (st_input_set_val (copy, 6.0, &error));
  g_assert_cmpfloat_with_epsilon (st_input_get_val (in), 5.0, 1e-9);

  g_object_unref (copy);
  g_object_unref (in);
  g_main_context_unref (ctx);
}

static gboolean
input_set_val_gobject (GObject * obj, gdouble val, GError ** error)
{
  return st_input_set_val (ST_INPUT (obj), val, error);
}

static void
on_val_reenter (GObject * obj, GParamSpec * pspec, gpointer user_data)
{
  STInput *in = ST_INPUT (obj);
  guint *hits = user_data;

  (void) pspec;
  (*hits)++;
  g_assert_cmpfloat (st_input_get_val (in), ==, 30.0);
  g_assert_true (st_input_set_flags (in, 1, NULL));
}

static void
test_input_reentrancy (TestFixture * fixture, gconstpointer user_data)
{
  guint hits = 0;
  GError *error = NULL;

  (void) user_data;
  g_signal_handlers_disconnect_by_data (fixture->input, &fixture->tracker);
  g_signal_connect (fixture->input, "notify::val",
		    G_CALLBACK (on_val_reenter), &hits);
  g_assert_true (st_input_set_val (fixture->input, 30.0, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (hits, ==, 1);
  g_assert_cmpuint (st_input_get_flags (fixture->input), ==, 1);
}

static void
test_input_notify_affinity (void)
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
  job.set_val_fn = input_set_val_gobject;
  job.object =
    G_OBJECT (st_input_new ("aff", "a", ST_UNIT_NULL, 0, 100, 1, 0, 0,
			    &error));
  g_assert_no_error (error);
  st_input_set_notify_context (ST_INPUT (job.object), ctx);
  g_signal_connect (job.object, "notify::val",
		    G_CALLBACK (io_affinity_on_notify), &job);

  writer = g_thread_new ("io-writer", io_affinity_writer_fn, &job);
  g_main_loop_run (job.loop);
  g_thread_join (writer);

  g_assert_cmpuint (job.notifies, ==, 1);
  g_assert_true (job.handler_thread == g_thread_self ());
  g_assert_cmpfloat (st_input_get_val (ST_INPUT (job.object)), ==, 40.0);

  g_object_unref (job.object);
  g_main_loop_unref (job.loop);
  g_main_context_pop_thread_default (ctx);
  g_main_context_unref (ctx);
}

static void
test_input_notify_idle_coalesce (void)
{
  GMainContext *affinity;
  GError *error = NULL;
  STInput *in;
  IoNotifyTracker tracker;
  guint i;

  memset (&tracker, 0, sizeof (tracker));
  affinity = g_main_context_new ();
  g_main_context_push_thread_default (affinity);
  in = st_input_new ("c", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);
  st_input_set_notify_context (in, affinity);
  g_signal_connect (in, "notify", G_CALLBACK (io_notify_tracker_on_notify),
		    &tracker);
  g_main_context_pop_thread_default (affinity);

  for (i = 1; i <= 10; i++)
    g_assert_true (st_input_set_val (in, (gdouble) i, &error));

  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  while (g_main_context_pending (affinity))
    g_main_context_iteration (affinity, FALSE);

  g_assert_cmpuint (tracker.val_notify_count, ==, 1);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (in), 10.0, 1e-9);

  io_notify_tracker_clear (&tracker);
  g_object_unref (in);
  g_main_context_unref (affinity);
}

static void
test_input_set_notify_context_pending (void)
{
  GMainContext *old_ctx;
  GMainContext *new_ctx;
  GError *error = NULL;
  STInput *in;
  IoNotifyTracker tracker;

  memset (&tracker, 0, sizeof (tracker));
  old_ctx = g_main_context_new ();
  new_ctx = g_main_context_new ();

  g_main_context_push_thread_default (old_ctx);
  in = st_input_new ("ctx", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);
  st_input_set_notify_context (in, old_ctx);
  g_signal_connect (in, "notify::val",
		    G_CALLBACK (io_notify_tracker_on_notify), &tracker);
  g_main_context_pop_thread_default (old_ctx);

  g_assert_true (st_input_set_val (in, 7.0, &error));
  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  st_input_set_notify_context (in, new_ctx);

  while (g_main_context_pending (old_ctx))
    g_main_context_iteration (old_ctx, FALSE);
  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  while (g_main_context_pending (new_ctx))
    g_main_context_iteration (new_ctx, FALSE);
  g_assert_cmpuint (tracker.val_notify_count, ==, 1);
  g_assert_cmpfloat_with_epsilon (st_input_get_val (in), 7.0, 1e-9);

  io_notify_tracker_clear (&tracker);
  g_object_unref (in);
  g_main_context_unref (old_ctx);
  g_main_context_unref (new_ctx);
}

static void
test_input_dispose_drops_pending (void)
{
  GMainContext *affinity;
  GError *error = NULL;
  STInput *in;
  IoNotifyTracker tracker;

  memset (&tracker, 0, sizeof (tracker));
  affinity = g_main_context_new ();
  g_main_context_push_thread_default (affinity);
  in = st_input_new ("disp", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);
  st_input_set_notify_context (in, affinity);
  g_signal_connect (in, "notify", G_CALLBACK (io_notify_tracker_on_notify),
		    &tracker);
  g_main_context_pop_thread_default (affinity);

  g_assert_true (st_input_set_val (in, 9.0, &error));
  g_assert_cmpuint (tracker.val_notify_count, ==, 0);

  g_object_run_dispose (G_OBJECT (in));

  while (g_main_context_pending (affinity))
    g_main_context_iteration (affinity, FALSE);

  g_assert_cmpuint (tracker.val_notify_count, ==, 0);
  g_assert_cmpuint (tracker.notify_count, ==, 0);

  io_notify_tracker_clear (&tracker);
  g_object_unref (in);
  g_main_context_unref (affinity);
}

typedef struct
{
  STInput *input;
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
      st_input_set_val (job->input, v, &error);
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
      (void) st_input_get_val (job->input);
      name = st_input_dup_name (job->input);
      g_free (name);
    }
  return NULL;
}

static void
test_input_concurrent_readers_writer (void)
{
  GError *error = NULL;
  ConcurrentJob job = { 0 };
  GThread *writer;
  GThread *r1;
  GThread *r2;

  job.input =
    st_input_new ("conc", "d", ST_UNIT_NULL, 0, 100, 1, 0, 0, &error);
  g_assert_no_error (error);

  writer = g_thread_new ("w", concurrent_writer_fn, &job);
  r1 = g_thread_new ("r1", concurrent_reader_fn, &job);
  r2 = g_thread_new ("r2", concurrent_reader_fn, &job);

  g_usleep (80000);
  job.stop = TRUE;
  g_thread_join (writer);
  g_thread_join (r1);
  g_thread_join (r2);

  g_assert_cmpfloat (st_input_get_val (job.input), >=, 0.0);
  g_assert_cmpfloat (st_input_get_val (job.input), <=, 100.0);
  g_object_unref (job.input);
}

static void
test_input_gobject_roundtrip (TestFixture * fixture, gconstpointer user_data)
{
  gchar *name = NULL;
  gdouble min = 0, max = 0, step = 0, val = 0;
  guint64 flags = 0;

  (void) user_data;
  g_object_set (fixture->input, "name", "via-gobject", NULL);
  g_object_set (fixture->input, "step", 1.0, NULL);
  g_object_set (fixture->input, "min", 1.0, NULL);
  g_object_set (fixture->input, "max", 90.0, NULL);
  g_object_set (fixture->input, "val", 10.0, NULL);
  g_object_set (fixture->input, "flags", (guint64) ST_IO_FLAG_NO_HISTORY,
		NULL);

  g_object_get (fixture->input,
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
  g_assert_cmpstr (st_input_get_name (fixture->input), ==, "via-gobject");
}

static void
test_input_gobject_set_silent_fail (TestFixture * fixture,
				    gconstpointer user_data)
{
  gdouble val_before;

  (void) user_data;
  val_before = st_input_get_val (fixture->input);
  g_test_expect_message ("libstarter-core", G_LOG_LEVEL_CRITICAL, "*");
  g_object_set (fixture->input, "val", 999.0, NULL);
  g_test_assert_expected_messages ();
  g_assert_cmpfloat_with_epsilon (st_input_get_val (fixture->input),
				  val_before, 1e-9);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/libstarter-core/input/initialization", TestFixture, NULL,
	      fixture_setup, test_input_initialization, fixture_teardown);
  g_test_add ("/libstarter-core/input/set-value-boundaries", TestFixture,
	      NULL, fixture_setup, test_input_set_value_boundaries,
	      fixture_teardown);
  g_test_add ("/libstarter-core/input/set-val-edges", TestFixture, NULL,
	      fixture_setup, test_input_set_val_edges, fixture_teardown);
  g_test_add ("/libstarter-core/input/set-min-max", TestFixture, NULL,
	      fixture_setup, test_input_set_min_max, fixture_teardown);
  g_test_add ("/libstarter-core/input/step-and-precision", TestFixture, NULL,
	      fixture_setup, test_input_step_and_precision, fixture_teardown);
  g_test_add ("/libstarter-core/input/set-step-batch", TestFixture, NULL,
	      fixture_setup, test_input_set_step_batch, fixture_teardown);
  g_test_add ("/libstarter-core/input/set-step-reject", TestFixture, NULL,
	      fixture_setup, test_input_set_step_reject, fixture_teardown);
  g_test_add ("/libstarter-core/input/snap-noop-no-notify", TestFixture, NULL,
	      fixture_setup, test_input_snap_noop_no_notify,
	      fixture_teardown);
  g_test_add ("/libstarter-core/input/no-redundant-signals", TestFixture,
	      NULL, fixture_setup, test_input_no_redundant_signals,
	      fixture_teardown);
  g_test_add ("/libstarter-core/input/metadata-notify", TestFixture, NULL,
	      fixture_setup, test_input_metadata_notify, fixture_teardown);
  g_test_add ("/libstarter-core/input/reentrancy", TestFixture, NULL,
	      fixture_setup, test_input_reentrancy, fixture_teardown);
  g_test_add ("/libstarter-core/input/gobject-roundtrip", TestFixture, NULL,
	      fixture_setup, test_input_gobject_roundtrip, fixture_teardown);
  g_test_add ("/libstarter-core/input/gobject-set-silent-fail", TestFixture,
	      NULL, fixture_setup, test_input_gobject_set_silent_fail,
	      fixture_teardown);
  g_test_add_func ("/libstarter-core/input/bad-new", test_input_bad_new);
  g_test_add_func ("/libstarter-core/input/new-snaps-with-warning",
		   test_input_new_snaps_with_warning);
  g_test_add_func ("/libstarter-core/input/dup", test_input_dup);
  g_test_add_func ("/libstarter-core/input/notify-affinity",
		   test_input_notify_affinity);
  g_test_add_func ("/libstarter-core/input/notify-idle-coalesce",
		   test_input_notify_idle_coalesce);
  g_test_add_func ("/libstarter-core/input/set-notify-context-pending",
		   test_input_set_notify_context_pending);
  g_test_add_func ("/libstarter-core/input/dispose-drops-pending",
		   test_input_dispose_drops_pending);
  g_test_add_func ("/libstarter-core/input/concurrent-readers-writer",
		   test_input_concurrent_readers_writer);

  return g_test_run ();
}
