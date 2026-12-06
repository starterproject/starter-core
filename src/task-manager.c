/*
 * starter-core - task-manager.c
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "task-manager.h"
#include "task-worker.h"

#include <string.h>

enum
{
  SIGNAL_TASK_SUBMITTED,
  SIGNAL_TASK_COMPLETED,
  SIGNAL_TASK_TIMED_OUT,
  SIGNAL_BACKPRESSURE,
  N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _STCoreTaskManager
{
  GObject parent_instance;

  GMutex lock;
  GCond cond;

  guint front_threads;
  guint back_threads;
  guint queue_depth;

  guint64 next_id;
  GSequence *pool;		/* ordered by task_id; holds STCoreTask* */
  GHashTable *by_id;		/* id -> STCoreTask* (same refs as pool) */
  GHashTable *completed;	/* id -> STCoreTaskState as gpointer */
  GHashTable *resources;	/* name -> guint64 holder id (boxed) */

  GPtrArray *workers;		/* STCoreTaskWorker* */
  GThread *sweeper;
  gboolean started;
  gboolean stopping;

  guint64 timed_out_count;
};

G_DEFINE_TYPE (STCoreTaskManager, st_core_task_manager, G_TYPE_OBJECT)
     static gint
       task_seq_cmp (gconstpointer a, gconstpointer b, gpointer user_data)
{
  const STCoreTask *ta = a;
  const STCoreTask *tb = b;
  guint64 ia, ib;

  (void) user_data;
  ia = st_core_task_get_id ((STCoreTask *) ta);
  ib = st_core_task_get_id ((STCoreTask *) tb);
  if (ia < ib)
    return -1;
  if (ia > ib)
    return 1;
  return 0;
}

static void
pool_task_destroy (gpointer data)
{
  g_object_unref (data);
}

static gboolean
resources_available_locked (STCoreTaskManager * self, STCoreTask * task)
{
  guint i, n;

  n = st_core_task_get_n_resources (task);
  for (i = 0; i < n; i++)
    {
      const gchar *name = st_core_task_get_resource (task, i);
      gpointer holder = g_hash_table_lookup (self->resources, name);

      if (holder != NULL)
	return FALSE;
    }
  return TRUE;
}

static void
acquire_resources_locked (STCoreTaskManager * self, STCoreTask * task)
{
  guint i, n;
  guint64 id = st_core_task_get_id (task);

  n = st_core_task_get_n_resources (task);
  for (i = 0; i < n; i++)
    {
      const gchar *name = st_core_task_get_resource (task, i);
      g_hash_table_insert (self->resources, g_strdup (name),
			   GSIZE_TO_POINTER ((gsize) id));
    }
}

static void
release_resources_locked (STCoreTaskManager * self, STCoreTask * task)
{
  guint i, n;
  guint64 id = st_core_task_get_id (task);

  n = st_core_task_get_n_resources (task);
  for (i = 0; i < n; i++)
    {
      const gchar *name = st_core_task_get_resource (task, i);
      gpointer holder = g_hash_table_lookup (self->resources, name);

      if (holder != NULL && (guint64) GPOINTER_TO_SIZE (holder) == id)
	g_hash_table_remove (self->resources, name);
    }
}

static STCoreTaskState
lookup_completed_locked (STCoreTaskManager * self, guint64 id)
{
  gpointer p =
    g_hash_table_lookup (self->completed, GSIZE_TO_POINTER ((gsize) id));

  if (p == NULL)
    return (STCoreTaskState) - 1;
  return (STCoreTaskState) GPOINTER_TO_INT (p);
}

typedef enum
{
  DEP_OK = 0,
  DEP_WAIT,
  DEP_FAILED
} DepStatus;

static DepStatus
deps_status_locked (STCoreTaskManager * self, STCoreTask * task)
{
  guint i, n;

  n = st_core_task_get_n_dependencies (task);
  for (i = 0; i < n; i++)
    {
      guint64 dep = st_core_task_get_dependency (task, i);
      STCoreTask *live;
      STCoreTaskState st;

      live =
	g_hash_table_lookup (self->by_id, GSIZE_TO_POINTER ((gsize) dep));
      if (live != NULL)
	{
	  st = st_core_task_get_state (live);
	  if (st == ST_CORE_TASK_STATE_RUNNING
	      || st == ST_CORE_TASK_STATE_PENDING)
	    return DEP_WAIT;
	  /* Should not stay in by_id once terminal; treat as wait. */
	  return DEP_WAIT;
	}

      st = lookup_completed_locked (self, dep);
      if ((gint) st < 0)
	return DEP_WAIT;	/* unknown / not submitted yet */
      if (st == ST_CORE_TASK_STATE_DONE)
	continue;
      return DEP_FAILED;
    }
  return DEP_OK;
}

static void
remove_from_pool_locked (STCoreTaskManager * self, STCoreTask * task)
{
  guint64 id = st_core_task_get_id (task);
  GSequenceIter *it;

  g_hash_table_remove (self->by_id, GSIZE_TO_POINTER ((gsize) id));

  for (it = g_sequence_get_begin_iter (self->pool);
       !g_sequence_iter_is_end (it); it = g_sequence_iter_next (it))
    {
      STCoreTask *t = g_sequence_get (it);

      if (st_core_task_get_id (t) == id)
	{
	  g_sequence_remove (it);
	  return;
	}
    }
}

static void cascade_cancel_locked (STCoreTaskManager * self,
				   guint64 failed_id);

static void
finish_task_locked (STCoreTaskManager * self, STCoreTask * task,
		    STCoreTaskState state)
{
  guint64 id = st_core_task_get_id (task);

  release_resources_locked (self, task);
  st_core_task_set_state (task, state);
  g_hash_table_insert (self->completed, GSIZE_TO_POINTER ((gsize) id),
		       GINT_TO_POINTER ((gint) state));
  remove_from_pool_locked (self, task);

  if (state == ST_CORE_TASK_STATE_TIMED_OUT)
    self->timed_out_count++;

  if (state != ST_CORE_TASK_STATE_DONE)
    cascade_cancel_locked (self, id);

  g_cond_broadcast (&self->cond);
}

static void
cascade_cancel_locked (STCoreTaskManager * self, guint64 failed_id)
{
  GList *to_cancel = NULL;
  GSequenceIter *it;
  GList *l;

  for (it = g_sequence_get_begin_iter (self->pool);
       !g_sequence_iter_is_end (it); it = g_sequence_iter_next (it))
    {
      STCoreTask *t = g_sequence_get (it);
      guint i, n;

      if (st_core_task_get_state (t) != ST_CORE_TASK_STATE_PENDING)
	continue;

      n = st_core_task_get_n_dependencies (t);
      for (i = 0; i < n; i++)
	{
	  if (st_core_task_get_dependency (t, i) == failed_id)
	    {
	      to_cancel = g_list_prepend (to_cancel, g_object_ref (t));
	      break;
	    }
	}
    }

  for (l = to_cancel; l != NULL; l = l->next)
    {
      STCoreTask *t = l->data;

      g_cancellable_cancel (st_core_task_get_cancellable (t));
      finish_task_locked (self, t, ST_CORE_TASK_STATE_CANCELLED);
      g_object_unref (t);
    }
  g_list_free (to_cancel);
}

static void
expire_if_needed_locked (STCoreTaskManager * self, STCoreTask * task,
			 gint64 now_us)
{
  if (st_core_task_get_state (task) != ST_CORE_TASK_STATE_PENDING)
    return;
  if (now_us < st_core_task_get_deadline (task))
    return;

  g_cancellable_cancel (st_core_task_get_cancellable (task));
  finish_task_locked (self, task, ST_CORE_TASK_STATE_TIMED_OUT);
  g_signal_emit (self, signals[SIGNAL_TASK_TIMED_OUT], 0, task);
}

static void
cancel_overdue_running_locked (STCoreTaskManager * self, gint64 now_us)
{
  GSequenceIter *it;

  for (it = g_sequence_get_begin_iter (self->pool);
       !g_sequence_iter_is_end (it); it = g_sequence_iter_next (it))
    {
      STCoreTask *t = g_sequence_get (it);

      if (st_core_task_get_state (t) != ST_CORE_TASK_STATE_RUNNING)
	continue;
      if (now_us < st_core_task_get_deadline (t))
	continue;
      g_cancellable_cancel (st_core_task_get_cancellable (t));
    }
}

static STCoreTask *
try_claim_locked (STCoreTaskManager * self)
{
  GSequenceIter *it;
  gint64 now_us = g_get_monotonic_time ();
  GList *expired_emit = NULL;

  cancel_overdue_running_locked (self, now_us);

  /* Expire pending tasks first (collect emits outside tight logic). */
  for (it = g_sequence_get_begin_iter (self->pool);
       !g_sequence_iter_is_end (it);)
    {
      STCoreTask *t = g_sequence_get (it);
      GSequenceIter *next = g_sequence_iter_next (it);

      if (st_core_task_get_state (t) == ST_CORE_TASK_STATE_PENDING
	  && now_us >= st_core_task_get_deadline (t))
	{
	  g_object_ref (t);
	  g_cancellable_cancel (st_core_task_get_cancellable (t));
	  finish_task_locked (self, t, ST_CORE_TASK_STATE_TIMED_OUT);
	  expired_emit = g_list_prepend (expired_emit, t);
	}
      it = next;
    }

  for (GList * l = expired_emit; l != NULL; l = l->next)
    {
      g_signal_emit (self, signals[SIGNAL_TASK_TIMED_OUT], 0, l->data);
      g_object_unref (l->data);
    }
  g_list_free (expired_emit);

  for (it = g_sequence_get_begin_iter (self->pool);
       !g_sequence_iter_is_end (it); it = g_sequence_iter_next (it))
    {
      STCoreTask *t = g_sequence_get (it);
      DepStatus ds;

      if (st_core_task_get_state (t) == ST_CORE_TASK_STATE_RUNNING)
	continue;
      if (st_core_task_get_state (t) != ST_CORE_TASK_STATE_PENDING)
	continue;

      expire_if_needed_locked (self, t, now_us);
      if (st_core_task_get_state (t) != ST_CORE_TASK_STATE_PENDING)
	continue;

      ds = deps_status_locked (self, t);
      if (ds == DEP_WAIT)
	continue;
      if (ds == DEP_FAILED)
	{
	  g_cancellable_cancel (st_core_task_get_cancellable (t));
	  finish_task_locked (self, t, ST_CORE_TASK_STATE_CANCELLED);
	  continue;
	}

      if (!resources_available_locked (self, t))
	continue;

      /* Claim */
      st_core_task_set_state (t, ST_CORE_TASK_STATE_RUNNING);
      acquire_resources_locked (self, t);
      return g_object_ref (t);
    }

  return NULL;
}

static void
st_core_task_manager_dispose (GObject * object)
{
  STCoreTaskManager *self = ST_CORE_TASK_MANAGER (object);

  st_core_task_manager_stop (self);

  G_OBJECT_CLASS (st_core_task_manager_parent_class)->dispose (object);
}

static void
st_core_task_manager_finalize (GObject * object)
{
  STCoreTaskManager *self = ST_CORE_TASK_MANAGER (object);

  if (self->workers)
    g_ptr_array_unref (self->workers);
  if (self->pool)
    g_sequence_free (self->pool);
  if (self->by_id)
    g_hash_table_unref (self->by_id);
  if (self->completed)
    g_hash_table_unref (self->completed);
  if (self->resources)
    g_hash_table_unref (self->resources);

  g_mutex_clear (&self->lock);
  g_cond_clear (&self->cond);

  G_OBJECT_CLASS (st_core_task_manager_parent_class)->finalize (object);
}

static void
st_core_task_manager_class_init (STCoreTaskManagerClass * klass)
{
  GObjectClass *oclass = G_OBJECT_CLASS (klass);

  oclass->dispose = st_core_task_manager_dispose;
  oclass->finalize = st_core_task_manager_finalize;

  signals[SIGNAL_TASK_SUBMITTED] =
    g_signal_new ("task-submitted", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  ST_CORE_TYPE_TASK);
  signals[SIGNAL_TASK_COMPLETED] =
    g_signal_new ("task-completed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  ST_CORE_TYPE_TASK, G_TYPE_UINT);
  signals[SIGNAL_TASK_TIMED_OUT] =
    g_signal_new ("task-timed-out", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  ST_CORE_TYPE_TASK);
  signals[SIGNAL_BACKPRESSURE] =
    g_signal_new ("backpressure", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_UINT);
}

static void
st_core_task_manager_init (STCoreTaskManager * self)
{
  g_mutex_init (&self->lock);
  g_cond_init (&self->cond);
  self->next_id = 1;
  self->pool = g_sequence_new (pool_task_destroy);
  self->by_id = g_hash_table_new (g_direct_hash, g_direct_equal);
  self->completed = g_hash_table_new (g_direct_hash, g_direct_equal);
  self->resources =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->workers = g_ptr_array_new_with_free_func (g_object_unref);
}

STCoreTaskManager *
st_core_task_manager_new (guint front_threads, guint back_threads,
			  guint queue_depth, GError ** error)
{
  STCoreTaskManager *self;

  if (back_threads == 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			   "task-back-threads must be >= 1");
      return NULL;
    }
  if (queue_depth == 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			   "task-queue-depth must be >= 1");
      return NULL;
    }

  self = g_object_new (ST_CORE_TYPE_TASK_MANAGER, NULL);
  self->front_threads = front_threads;
  self->back_threads = back_threads;
  self->queue_depth = queue_depth;
  return self;
}

static gpointer
timeout_sweeper_func (gpointer data)
{
  STCoreTaskManager *self = data;

  while (TRUE)
    {
      GList *expired_emit = NULL;
      GSequenceIter *it;
      gint64 now_us;

      g_mutex_lock (&self->lock);
      if (self->stopping)
	{
	  g_mutex_unlock (&self->lock);
	  break;
	}

      now_us = g_get_monotonic_time ();
      cancel_overdue_running_locked (self, now_us);

      for (it = g_sequence_get_begin_iter (self->pool);
	   !g_sequence_iter_is_end (it);)
	{
	  STCoreTask *t = g_sequence_get (it);
	  GSequenceIter *next = g_sequence_iter_next (it);

	  if (st_core_task_get_state (t) == ST_CORE_TASK_STATE_PENDING
	      && now_us >= st_core_task_get_deadline (t))
	    {
	      g_object_ref (t);
	      g_cancellable_cancel (st_core_task_get_cancellable (t));
	      finish_task_locked (self, t, ST_CORE_TASK_STATE_TIMED_OUT);
	      expired_emit = g_list_prepend (expired_emit, t);
	    }
	  it = next;
	}
      g_cond_broadcast (&self->cond);
      g_mutex_unlock (&self->lock);

      for (GList * l = expired_emit; l != NULL; l = l->next)
	{
	  g_signal_emit (self, signals[SIGNAL_TASK_TIMED_OUT], 0, l->data);
	  g_object_unref (l->data);
	}
      g_list_free (expired_emit);

      g_usleep (20000);
    }

  return NULL;
}

gboolean
st_core_task_manager_start (STCoreTaskManager * self, GError ** error)
{
  guint i;

  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), FALSE);

  g_mutex_lock (&self->lock);
  if (self->started)
    {
      g_mutex_unlock (&self->lock);
      return TRUE;
    }
  self->stopping = FALSE;

  for (i = 0; i < self->back_threads; i++)
    {
      STCoreTaskWorker *w = st_core_task_worker_new (self, i);
      GError *local = NULL;

      if (!st_core_task_worker_start (w, &local))
	{
	  g_mutex_unlock (&self->lock);
	  g_propagate_error (error, local);
	  g_object_unref (w);
	  st_core_task_manager_stop (self);
	  return FALSE;
	}
      g_ptr_array_add (self->workers, w);
    }

  self->sweeper =
    g_thread_try_new ("st-task-sweep", timeout_sweeper_func, self, error);
  if (self->sweeper == NULL)
    {
      g_mutex_unlock (&self->lock);
      st_core_task_manager_stop (self);
      return FALSE;
    }

  self->started = TRUE;
  g_mutex_unlock (&self->lock);
  return TRUE;
}

void
st_core_task_manager_stop (STCoreTaskManager * self)
{
  GPtrArray *workers = NULL;
  GThread *sweeper = NULL;
  guint i;

  g_return_if_fail (ST_CORE_IS_TASK_MANAGER (self));

  g_mutex_lock (&self->lock);
  self->stopping = TRUE;
  g_cond_broadcast (&self->cond);
  if (self->workers && self->workers->len > 0)
    {
      workers = self->workers;
      self->workers = g_ptr_array_new_with_free_func (g_object_unref);
    }
  sweeper = self->sweeper;
  self->sweeper = NULL;
  self->started = FALSE;
  g_mutex_unlock (&self->lock);

  if (sweeper)
    g_thread_join (sweeper);

  if (workers)
    {
      for (i = 0; i < workers->len; i++)
	st_core_task_worker_stop (workers->pdata[i]);
      g_ptr_array_unref (workers);
    }

  g_mutex_lock (&self->lock);
  while (!g_sequence_iter_is_end (g_sequence_get_begin_iter (self->pool)))
    {
      GSequenceIter *it = g_sequence_get_begin_iter (self->pool);
      STCoreTask *t = g_object_ref (g_sequence_get (it));

      g_cancellable_cancel (st_core_task_get_cancellable (t));
      if (st_core_task_get_state (t) == ST_CORE_TASK_STATE_PENDING
	  || st_core_task_get_state (t) == ST_CORE_TASK_STATE_RUNNING)
	finish_task_locked (self, t, ST_CORE_TASK_STATE_CANCELLED);
      g_object_unref (t);
    }
  g_mutex_unlock (&self->lock);
}

gboolean
st_core_task_manager_submit (STCoreTaskManager * self, STCoreTask * task,
			     GError ** error)
{
  guint pending;
  guint64 id;
  gint64 now;

  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), FALSE);
  g_return_val_if_fail (ST_CORE_IS_TASK (task), FALSE);

  if (st_core_task_get_timeout_ms (task) == 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			   "task timeout_ms must be > 0");
      return FALSE;
    }

  g_mutex_lock (&self->lock);

  if (self->stopping)
    {
      g_mutex_unlock (&self->lock);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED,
			   "task manager is stopping");
      return FALSE;
    }

  pending = g_sequence_get_length (self->pool);
  if (pending >= self->queue_depth)
    {
      g_mutex_unlock (&self->lock);
      g_signal_emit (self, signals[SIGNAL_BACKPRESSURE], 0, pending);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
			   "task queue full");
      return FALSE;
    }

  id = self->next_id++;
  st_core_task_set_id (task, id);
  st_core_task_set_state (task, ST_CORE_TASK_STATE_PENDING);
  now = g_get_monotonic_time ();
  st_core_task_set_deadline (task,
			     now +
			     ((gint64) st_core_task_get_timeout_ms (task) *
			      1000));

  g_object_ref (task);
  g_sequence_insert_sorted (self->pool, task, task_seq_cmp, NULL);
  g_hash_table_insert (self->by_id, GSIZE_TO_POINTER ((gsize) id), task);

  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);

  g_signal_emit (self, signals[SIGNAL_TASK_SUBMITTED], 0, task);
  return TRUE;
}

guint
st_core_task_manager_get_front_threads (STCoreTaskManager * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), 0);
  return self->front_threads;
}

guint
st_core_task_manager_get_back_threads (STCoreTaskManager * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), 0);
  return self->back_threads;
}

guint
st_core_task_manager_get_queue_depth (STCoreTaskManager * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), 0);
  return self->queue_depth;
}

guint
st_core_task_manager_get_pending_count (STCoreTaskManager * self)
{
  guint n;

  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), 0);
  g_mutex_lock (&self->lock);
  n = g_sequence_get_length (self->pool);
  g_mutex_unlock (&self->lock);
  return n;
}

guint64
st_core_task_manager_get_timed_out_count (STCoreTaskManager * self)
{
  guint64 n;

  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), 0);
  g_mutex_lock (&self->lock);
  n = self->timed_out_count;
  g_mutex_unlock (&self->lock);
  return n;
}

STCoreTask *
st_core_task_manager_claim_next (STCoreTaskManager * self,
				 GCancellable * worker_cancel)
{
  STCoreTask *task = NULL;

  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (self), NULL);

  g_mutex_lock (&self->lock);
  for (;;)
    {
      if (self->stopping
	  || (worker_cancel && g_cancellable_is_cancelled (worker_cancel)))
	{
	  g_mutex_unlock (&self->lock);
	  return NULL;
	}

      task = try_claim_locked (self);
      if (task != NULL)
	{
	  g_mutex_unlock (&self->lock);
	  return task;
	}

      /* Wait until submit/complete; wake periodically for timeouts. */
      {
	gint64 deadline = g_get_monotonic_time () + (G_TIME_SPAN_SECOND / 5);
	GSequenceIter *it = g_sequence_get_begin_iter (self->pool);

	if (!g_sequence_iter_is_end (it))
	  {
	    STCoreTask *t = g_sequence_get (it);
	    gint64 d = st_core_task_get_deadline (t);

	    if (st_core_task_get_state (t) == ST_CORE_TASK_STATE_PENDING
		&& d < deadline)
	      deadline = d;
	  }
	g_cond_wait_until (&self->cond, &self->lock, deadline);
      }
    }
}

void
st_core_task_manager_complete (STCoreTaskManager * self, STCoreTask * task,
			       gboolean ok, const GError * error)
{
  STCoreTaskState state;

  g_return_if_fail (ST_CORE_IS_TASK_MANAGER (self));
  g_return_if_fail (ST_CORE_IS_TASK (task));

  (void) error;

  if (g_cancellable_is_cancelled (st_core_task_get_cancellable (task)))
    {
      gint64 now = g_get_monotonic_time ();

      if (now >= st_core_task_get_deadline (task))
	state = ST_CORE_TASK_STATE_TIMED_OUT;
      else
	state = ST_CORE_TASK_STATE_CANCELLED;
    }
  else if (ok)
    state = ST_CORE_TASK_STATE_DONE;
  else
    state = ST_CORE_TASK_STATE_FAILED;

  g_mutex_lock (&self->lock);
  if (st_core_task_get_state (task) == ST_CORE_TASK_STATE_RUNNING)
    finish_task_locked (self, task, state);
  g_mutex_unlock (&self->lock);

  if (state == ST_CORE_TASK_STATE_TIMED_OUT)
    g_signal_emit (self, signals[SIGNAL_TASK_TIMED_OUT], 0, task);
  g_signal_emit (self, signals[SIGNAL_TASK_COMPLETED], 0, task,
		 (guint) state);
}

void
st_core_task_manager_wakeup (STCoreTaskManager * self)
{
  g_return_if_fail (ST_CORE_IS_TASK_MANAGER (self));
  g_mutex_lock (&self->lock);
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
}
