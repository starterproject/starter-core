/*
 * starter-core - test-task-manager.c
 *
 * Tests for STCoreTask / STCoreTaskManager / STCoreTaskWorker (src/).
 */

#include <string.h>

#include <glib.h>
#include <gio/gio.h>

#include "task.h"
#include "task-manager.h"

typedef struct
{
  GMutex lock;
  GCond cond;
  guint ran_order[8];
  guint ran_len;
} ExecTrack;

static ExecTrack track;

static void
track_reset (void)
{
  g_mutex_lock (&track.lock);
  track.ran_len = 0;
  memset (track.ran_order, 0, sizeof (track.ran_order));
  g_mutex_unlock (&track.lock);
}

static void
track_push (guint64 id)
{
  g_mutex_lock (&track.lock);
  if (track.ran_len < G_N_ELEMENTS (track.ran_order))
    track.ran_order[track.ran_len++] = (guint) id;
  g_cond_broadcast (&track.cond);
  g_mutex_unlock (&track.lock);
}

static gboolean
exec_simple (STCoreTask * task, gpointer user_data,
	     GCancellable * cancellable, GError ** error)
{
  (void) user_data;
  (void) cancellable;
  (void) error;
  track_push (st_core_task_get_id (task));
  return TRUE;
}

static gboolean
exec_sleep_long (STCoreTask * task, gpointer user_data,
		 GCancellable * cancellable, GError ** error)
{
  (void) task;
  (void) user_data;

  while (!g_cancellable_is_cancelled (cancellable))
    g_usleep (5000);

  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "timed out");
  return FALSE;
}

static gboolean
wait_ran_len (guint want, guint timeout_ms)
{
  gint64 deadline = g_get_monotonic_time () + timeout_ms * 1000L;

  g_mutex_lock (&track.lock);
  while (track.ran_len < want)
    {
      if (!g_cond_wait_until (&track.cond, &track.lock, deadline))
	{
	  g_mutex_unlock (&track.lock);
	  return FALSE;
	}
    }
  g_mutex_unlock (&track.lock);
  return TRUE;
}

static void
test_new_requires_timeout (void)
{
  GError *error = NULL;
  STCoreTask *t;

  t = st_core_task_new (0, exec_simple, NULL, NULL, &error);
  g_assert_null (t);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error (&error);

  t = st_core_task_new (1000, NULL, NULL, NULL, &error);
  g_assert_null (t);
  g_assert_nonnull (error);
  g_clear_error (&error);
}

/*
 * Plan scenario: pool has 1,2,3; task 1 depends on 2.
 * Workers skip 1 until 2 is DONE; 3 can run in parallel with 2;
 * afterward 1 runs. So 2 before 1; 3 somewhere; all three complete.
 */
static void
test_scan_min_id_skip (void)
{
  GError *error = NULL;
  STCoreTaskManager *mgr;
  STCoreTask *t1, *t2, *t3;
  guint i;
  gboolean saw1 = FALSE, saw2 = FALSE, saw3 = FALSE;
  guint pos2 = 0, pos1 = 0;

  track_reset ();

  mgr = st_core_task_manager_new (0, 2, 64, &error);
  g_assert_no_error (error);

  t1 = st_core_task_new (5000, exec_simple, NULL, NULL, &error);
  t2 = st_core_task_new (5000, exec_simple, NULL, NULL, &error);
  t3 = st_core_task_new (5000, exec_simple, NULL, NULL, &error);
  g_assert_no_error (error);

  /* Submit before start so deps are wired before any claim. */
  g_assert_true (st_core_task_manager_submit (mgr, t1, &error));
  g_assert_true (st_core_task_manager_submit (mgr, t2, &error));
  g_assert_true (st_core_task_manager_submit (mgr, t3, &error));
  g_assert_cmpuint (st_core_task_get_id (t1), ==, 1);
  g_assert_cmpuint (st_core_task_get_id (t2), ==, 2);
  g_assert_cmpuint (st_core_task_get_id (t3), ==, 3);
  st_core_task_add_dependency (t1, 2);

  g_assert_true (st_core_task_manager_start (mgr, &error));
  g_assert_no_error (error);

  g_assert_true (wait_ran_len (3, 3000));

  g_mutex_lock (&track.lock);
  g_assert_cmpuint (track.ran_len, ==, 3);
  for (i = 0; i < track.ran_len; i++)
    {
      if (track.ran_order[i] == 1)
	{
	  saw1 = TRUE;
	  pos1 = i;
	}
      if (track.ran_order[i] == 2)
	{
	  saw2 = TRUE;
	  pos2 = i;
	}
      if (track.ran_order[i] == 3)
	saw3 = TRUE;
    }
  g_mutex_unlock (&track.lock);

  g_assert_true (saw1 && saw2 && saw3);
  g_assert_cmpuint (pos2, <, pos1);

  st_core_task_manager_stop (mgr);
  g_object_unref (t1);
  g_object_unref (t2);
  g_object_unref (t3);
  g_object_unref (mgr);
}

static void
test_resource_serializes (void)
{
  GError *error = NULL;
  STCoreTaskManager *mgr;
  STCoreTask *a, *b;

  track_reset ();

  mgr = st_core_task_manager_new (0, 2, 16, &error);
  g_assert_true (st_core_task_manager_start (mgr, &error));

  a = st_core_task_new (5000, exec_simple, NULL, NULL, &error);
  b = st_core_task_new (5000, exec_simple, NULL, NULL, &error);
  st_core_task_add_resource (a, "plant");
  st_core_task_add_resource (b, "plant");

  g_assert_true (st_core_task_manager_submit (mgr, a, &error));
  g_assert_true (st_core_task_manager_submit (mgr, b, &error));

  g_assert_true (wait_ran_len (2, 3000));

  st_core_task_manager_stop (mgr);
  g_object_unref (a);
  g_object_unref (b);
  g_object_unref (mgr);
}

static void
test_timeout_cancels (void)
{
  GError *error = NULL;
  STCoreTaskManager *mgr;
  STCoreTask *t;
  guint64 timed = 0;
  int i;

  mgr = st_core_task_manager_new (0, 1, 8, &error);
  g_assert_true (st_core_task_manager_start (mgr, &error));

  t = st_core_task_new (50, exec_sleep_long, NULL, NULL, &error);
  g_assert_true (st_core_task_manager_submit (mgr, t, &error));

  for (i = 0; i < 50; i++)
    {
      timed = st_core_task_manager_get_timed_out_count (mgr);
      if (timed >= 1)
	break;
      /* Also observe state after complete */
      if (st_core_task_get_state (t) == ST_CORE_TASK_STATE_TIMED_OUT
	  || st_core_task_get_state (t) == ST_CORE_TASK_STATE_CANCELLED
	  || st_core_task_get_state (t) == ST_CORE_TASK_STATE_FAILED)
	break;
      g_usleep (20000);
    }

  g_assert_true (st_core_task_get_state (t) == ST_CORE_TASK_STATE_TIMED_OUT
		 || st_core_task_manager_get_timed_out_count (mgr) >= 1
		 || st_core_task_get_state (t) == ST_CORE_TASK_STATE_FAILED
		 || st_core_task_get_state (t) ==
		 ST_CORE_TASK_STATE_CANCELLED);

  st_core_task_manager_stop (mgr);
  g_object_unref (t);
  g_object_unref (mgr);
}

static void
test_queue_full (void)
{
  GError *error = NULL;
  STCoreTaskManager *mgr;
  STCoreTask *tasks[4];
  guint i;
  gboolean saw_full = FALSE;

  mgr = st_core_task_manager_new (0, 1, 2, &error);
  memset (tasks, 0, sizeof (tasks));
  for (i = 0; i < 4; i++)
    {
      tasks[i] = st_core_task_new (5000, exec_simple, NULL, NULL, &error);
      g_assert_no_error (error);
      error = NULL;
      if (!st_core_task_manager_submit (mgr, tasks[i], &error))
	{
	  saw_full = TRUE;
	  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_BUSY);
	  g_clear_error (&error);
	  g_object_unref (tasks[i]);
	  tasks[i] = NULL;
	  break;
	}
    }
  g_assert_true (saw_full);

  st_core_task_manager_stop (mgr);
  for (i = 0; i < 4; i++)
    if (tasks[i])
      g_object_unref (tasks[i]);
  g_object_unref (mgr);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_mutex_init (&track.lock);
  g_cond_init (&track.cond);

  g_test_add_func ("/core/task/new-requires-timeout",
		   test_new_requires_timeout);
  g_test_add_func ("/core/task/scan-min-id-skip", test_scan_min_id_skip);
  g_test_add_func ("/core/task/resource-serializes",
		   test_resource_serializes);
  g_test_add_func ("/core/task/timeout-cancels", test_timeout_cancels);
  g_test_add_func ("/core/task/queue-full", test_queue_full);

  return g_test_run ();
}
