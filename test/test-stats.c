/*
 * starter core - test-stats.c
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
#include <math.h>
#include <starter/stats.h>

typedef struct
{
  guint changed_signal_count;
  GMainContext *affinity;
  gboolean on_affinity;
} SignalTracker;

static void
on_stats_changed (STStats * stats, gpointer user_data)
{
  SignalTracker *tracker = user_data;

  (void) stats;
  tracker->changed_signal_count++;
  if (tracker->affinity != NULL)
    tracker->on_affinity = g_main_context_is_owner (tracker->affinity);
}

typedef struct
{
  STStats *stats;
  SignalTracker tracker;
} TestFixture;

static void
fixture_setup (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  fixture->stats = st_stats_new ("starter-daemon-metrics");
  fixture->tracker.changed_signal_count = 0;
  fixture->tracker.affinity = NULL;
  fixture->tracker.on_affinity = FALSE;

  g_signal_connect (fixture->stats, "changed", G_CALLBACK (on_stats_changed),
		    &fixture->tracker);
}

static void
fixture_teardown (TestFixture * fixture, gconstpointer user_data)
{
  (void) user_data;
  g_clear_object (&fixture->stats);
}

static void
test_stats_initialization (TestFixture * fixture, gconstpointer user_data)
{
  const STStatsEntry *cpu;
  const STStatsEntry *vmrss;

  (void) user_data;
  g_assert_cmpstr (st_stats_get_name (fixture->stats), ==,
		   "starter-daemon-metrics");

  cpu = st_stats_get_cpu (fixture->stats);
  vmrss = st_stats_get_vmrss (fixture->stats);

  g_assert_cmpfloat (cpu->min, ==, G_MAXDOUBLE);
  g_assert_cmpfloat (cpu->max, ==, G_MINDOUBLE);
  g_assert_cmpfloat_with_epsilon (cpu->last, 0.0, 1e-9);

  g_assert_cmpfloat (vmrss->min, ==, G_MAXDOUBLE);
  g_assert_cmpfloat (vmrss->max, ==, G_MINDOUBLE);
}

static void
test_stats_null_name_soft (void)
{
  STStats *stats;
  gchar *dup;

  stats = st_stats_new (NULL);
  g_assert_nonnull (stats);
  g_assert_cmpstr (st_stats_get_name (stats), ==, "");

  dup = st_stats_dup_name (stats);
  g_assert_cmpstr (dup, ==, "");
  g_free (dup);

  st_stats_set_name (stats, NULL);
  g_assert_cmpstr (st_stats_get_name (stats), ==, "");

  g_object_unref (stats);
}

static void
test_stats_entry_updates (TestFixture * fixture, gconstpointer user_data)
{
  STStatsEntry mock_entry;

  (void) fixture;
  (void) user_data;
  st_entry_init (&mock_entry);

  st_entry_update (&mock_entry, 45.5);
  g_assert_cmpfloat_with_epsilon (mock_entry.min, 45.5, 1e-9);
  g_assert_cmpfloat_with_epsilon (mock_entry.max, 45.5, 1e-9);
  g_assert_cmpfloat_with_epsilon (mock_entry.last, 45.5, 1e-9);

  st_entry_update (&mock_entry, 12.0);
  g_assert_cmpfloat_with_epsilon (mock_entry.min, 12.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (mock_entry.max, 45.5, 1e-9);
  g_assert_cmpfloat_with_epsilon (mock_entry.last, 12.0, 1e-9);

  st_entry_update (&mock_entry, 88.2);
  g_assert_cmpfloat_with_epsilon (mock_entry.min, 12.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (mock_entry.max, 88.2, 1e-9);
  g_assert_cmpfloat_with_epsilon (mock_entry.last, 88.2, 1e-9);
}

static void
test_stats_signal_thresholds (TestFixture * fixture, gconstpointer user_data)
{
  STStatsEntry sample;

  (void) user_data;
  sample.min = 10.0;
  sample.max = 50.0;
  sample.last = 30.0;

  st_stats_set_cpu (fixture->stats, &sample);
  g_assert_cmpint (fixture->tracker.changed_signal_count, ==, 1);

  sample.last = 30.5;
  st_stats_set_cpu (fixture->stats, &sample);
  g_assert_cmpint (fixture->tracker.changed_signal_count, ==, 1);

  sample.last = 32.0;
  st_stats_set_cpu (fixture->stats, &sample);
  g_assert_cmpint (fixture->tracker.changed_signal_count, ==, 2);
}

static void
test_stats_changed_affinity (void)
{
  STStats *stats;
  SignalTracker tracker = { 0 };
  GMainContext *ctx;
  STStatsEntry sample = {.min = 1.0,.max = 2.0,.last = 1.5 };

  ctx = g_main_context_new ();
  stats = st_stats_new ("affinity");
  st_stats_set_notify_context (stats, ctx);
  tracker.affinity = ctx;
  g_signal_connect (stats, "changed", G_CALLBACK (on_stats_changed),
		    &tracker);

  st_stats_set_cpu (stats, &sample);
  g_assert_cmpint (tracker.changed_signal_count, ==, 0);

  while (g_main_context_iteration (ctx, FALSE))
    ;

  g_assert_cmpint (tracker.changed_signal_count, ==, 1);
  g_assert_true (tracker.on_affinity);

  g_object_unref (stats);
  g_main_context_unref (ctx);
}

static void
test_stats_duplication_and_bulk (TestFixture * fixture,
				 gconstpointer user_data)
{
  STStatsEntry item = {.min = 5.0,.max = 25.0,.last = 15.0 };
  STStats *cloned;
  STStatsEntry retrieved_vmsize;
  const gchar *name_out = NULL;
  gchar *dup_name;

  (void) user_data;
  st_stats_set_vmsize (fixture->stats, &item);

  cloned = st_stats_dup (fixture->stats);
  g_assert_cmpstr (st_stats_get_name (cloned), ==, "starter-daemon-metrics");
  g_assert_cmpfloat_with_epsilon (st_stats_get_vmsize (cloned)->last, 15.0,
				  1e-9);
  g_assert_cmpfloat_with_epsilon (st_stats_get_vmsize (cloned)->max, 25.0,
				  1e-9);

  st_stats_get_full (fixture->stats, &name_out, &retrieved_vmsize,
		     NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);

  g_assert_cmpstr (name_out, ==, "starter-daemon-metrics");
  g_assert_cmpfloat_with_epsilon (retrieved_vmsize.last, 15.0, 1e-9);

  dup_name = st_stats_dup_name (fixture->stats);
  g_assert_cmpstr (dup_name, ==, "starter-daemon-metrics");
  g_free (dup_name);

  g_object_unref (cloned);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/libstarter-core/stats/initialization",
	      TestFixture, NULL,
	      fixture_setup, test_stats_initialization, fixture_teardown);

  g_test_add_func ("/libstarter-core/stats/null-name-soft",
		   test_stats_null_name_soft);

  g_test_add ("/libstarter-core/stats/entry-updates",
	      TestFixture, NULL,
	      fixture_setup, test_stats_entry_updates, fixture_teardown);

  g_test_add ("/libstarter-core/stats/signal-thresholds",
	      TestFixture, NULL,
	      fixture_setup, test_stats_signal_thresholds, fixture_teardown);

  g_test_add_func ("/libstarter-core/stats/changed-affinity",
		   test_stats_changed_affinity);

  g_test_add ("/libstarter-core/stats/duplication-and-bulk",
	      TestFixture, NULL,
	      fixture_setup, test_stats_duplication_and_bulk,
	      fixture_teardown);

  return g_test_run ();
}
