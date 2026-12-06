/*
 * starter core - test-process-stats-collector.c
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

#include <math.h>
#include <string.h>

#include <glib.h>
#include <gio/gio.h>
#include <starter/stats.h>
#include <starter/stats-collector.h>
#include <starter/process-stats-collector.h>

typedef struct
{
  GMainLoop *loop;
  STStats *stats;
  STProcessStatsCollector *collector;
  guint changed_count;
  gint64 first_changed_us;
  gint64 second_changed_us;
} TestContext;

static gboolean
on_test_timeout (gpointer user_data)
{
  TestContext *ctx = user_data;

  g_main_loop_quit (ctx->loop);
  return G_SOURCE_REMOVE;
}

static void
on_stats_changed (STStats * stats, gpointer user_data)
{
  TestContext *ctx = user_data;

  (void) stats;
  ctx->changed_count++;
  if (ctx->changed_count == 1)
    ctx->first_changed_us = g_get_monotonic_time ();
  else if (ctx->changed_count == 2)
    {
      ctx->second_changed_us = g_get_monotonic_time ();
      g_main_loop_quit (ctx->loop);
    }
}

typedef struct
{
  STStats *stats;
} TestFixture;

static void
fixture_setup (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  fixture->stats = st_stats_new ("test-process-metrics");
}

static void
fixture_teardown (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  g_clear_object (&fixture->stats);
}

static void
test_collector_automatic_cycle (TestFixture * fixture,
				gconstpointer user_data)
{
  TestContext ctx;
  const STStatsEntry *cpu;
  const STStatsEntry *vmrss;
  const STStatsEntry *threads;
  const STStatsEntry *icswitch;
  const STStatsEntry *io_read;
  gint64 gap_us;

  (void) user_data;
  memset (&ctx, 0, sizeof (ctx));
  ctx.loop = g_main_loop_new (NULL, FALSE);
  ctx.stats = fixture->stats;

  g_signal_connect (ctx.stats, "changed", G_CALLBACK (on_stats_changed),
		    &ctx);

  /* 500 ms timer: rate math must use real Δt, not a hard-coded 5 s. */
  ctx.collector = st_process_stats_collector_new (ctx.stats, 500);
  g_assert_nonnull (ctx.collector);
  g_assert_true (ST_IS_STATS_COLLECTOR (ctx.collector));

  g_timeout_add (3000, on_test_timeout, &ctx);
  g_main_loop_run (ctx.loop);

  g_assert_cmpuint (ctx.changed_count, >=, 1);

  cpu = st_stats_get_cpu (ctx.stats);
  vmrss = st_stats_get_vmrss (ctx.stats);
  threads = st_stats_get_threads (ctx.stats);
  icswitch = st_stats_get_icswitch (ctx.stats);
  io_read = st_stats_get_io_read (ctx.stats);

  g_assert_cmpfloat (vmrss->last, >, 0.0);
  g_assert_cmpfloat (threads->last, >=, 1.0);
  g_assert_cmpfloat (cpu->last, >=, 0.0);
  g_assert_true (isfinite (icswitch->last));
  g_assert_true (isfinite (io_read->last));
  g_assert_cmpfloat (icswitch->last, >=, 0.0);
  g_assert_cmpfloat (io_read->last, >=, 0.0);

  if (ctx.changed_count >= 2)
    {
      gap_us = ctx.second_changed_us - ctx.first_changed_us;
      /* Interval is 500 ms; allow jitter, reject 5 s-scale gaps. */
      g_assert_cmpint (gap_us, >=, 200000);
      g_assert_cmpint (gap_us, <, 2000000);
    }

  g_main_loop_unref (ctx.loop);
  g_clear_object (&ctx.collector);
}

static void
test_collector_custom_context (TestFixture * fixture, gconstpointer user_data)
{
  GMainContext *ctx;
  GMainLoop *loop;
  STProcessStatsCollector *collector;
  TestContext tctx;
  GSource *timeout_src;

  (void) user_data;
  memset (&tctx, 0, sizeof (tctx));
  ctx = g_main_context_new ();
  loop = g_main_loop_new (ctx, FALSE);
  tctx.loop = loop;
  tctx.stats = fixture->stats;

  st_stats_set_notify_context (fixture->stats, ctx);
  g_signal_connect (fixture->stats, "changed", G_CALLBACK (on_stats_changed),
		    &tctx);

  collector = st_process_stats_collector_new (fixture->stats, 500);
  st_stats_collector_set_context (ST_STATS_COLLECTOR (collector), ctx);

  timeout_src = g_timeout_source_new (2500);
  g_source_set_callback (timeout_src, on_test_timeout, &tctx, NULL);
  g_source_attach (timeout_src, ctx);
  g_source_unref (timeout_src);

  g_main_loop_run (loop);

  g_assert_cmpuint (tctx.changed_count, >=, 1);

  g_clear_object (&collector);
  g_main_loop_unref (loop);
  g_main_context_unref (ctx);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/libstarter-core/process-stats-collector/automatic-cycle",
	      TestFixture, NULL,
	      fixture_setup, test_collector_automatic_cycle,
	      fixture_teardown);

  g_test_add ("/libstarter-core/process-stats-collector/custom-context",
	      TestFixture, NULL,
	      fixture_setup, test_collector_custom_context, fixture_teardown);

  return g_test_run ();
}
