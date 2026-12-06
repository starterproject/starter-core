/*
 * starter-core - task-worker.c
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "task-worker.h"

struct _STCoreTaskWorker
{
  GObject parent_instance;

  STCoreTaskManager *manager;	/* weak-ish: borrowed, manager owns worker */
  guint index;
  GThread *thread;
  GCancellable *cancel;
  gboolean started;
};

G_DEFINE_TYPE (STCoreTaskWorker, st_core_task_worker, G_TYPE_OBJECT)
     static gpointer worker_thread_func (gpointer data)
{
  STCoreTaskWorker *self = data;

  while (!g_cancellable_is_cancelled (self->cancel))
    {
      STCoreTask *task;
      GError *error = NULL;
      gboolean ok;

      task = st_core_task_manager_claim_next (self->manager, self->cancel);
      if (task == NULL)
	break;

      ok = st_core_task_run_execute (task, &error);
      st_core_task_manager_complete (self->manager, task, ok, error);
      if (error)
	g_error_free (error);
      g_object_unref (task);
    }

  return NULL;
}

static void
st_core_task_worker_dispose (GObject * object)
{
  STCoreTaskWorker *self = ST_CORE_TASK_WORKER (object);

  st_core_task_worker_stop (self);
  g_clear_object (&self->cancel);

  G_OBJECT_CLASS (st_core_task_worker_parent_class)->dispose (object);
}

static void
st_core_task_worker_class_init (STCoreTaskWorkerClass * klass)
{
  GObjectClass *oclass = G_OBJECT_CLASS (klass);

  oclass->dispose = st_core_task_worker_dispose;
}

static void
st_core_task_worker_init (STCoreTaskWorker * self)
{
  self->cancel = g_cancellable_new ();
}

STCoreTaskWorker *
st_core_task_worker_new (STCoreTaskManager * manager, guint index)
{
  STCoreTaskWorker *self;

  g_return_val_if_fail (ST_CORE_IS_TASK_MANAGER (manager), NULL);

  self = g_object_new (ST_CORE_TYPE_TASK_WORKER, NULL);
  self->manager = manager;
  self->index = index;
  return self;
}

gboolean
st_core_task_worker_start (STCoreTaskWorker * self, GError ** error)
{
  gchar *name;

  g_return_val_if_fail (ST_CORE_IS_TASK_WORKER (self), FALSE);

  if (self->started)
    return TRUE;

  name = g_strdup_printf ("st-task-back-%u", self->index);
  self->thread = g_thread_try_new (name, worker_thread_func, self, error);
  g_free (name);
  if (self->thread == NULL)
    return FALSE;

  self->started = TRUE;
  return TRUE;
}

void
st_core_task_worker_stop (STCoreTaskWorker * self)
{
  g_return_if_fail (ST_CORE_IS_TASK_WORKER (self));

  if (!self->started)
    return;

  g_cancellable_cancel (self->cancel);
  st_core_task_manager_wakeup (self->manager);

  if (self->thread)
    {
      g_thread_join (self->thread);
      self->thread = NULL;
    }
  self->started = FALSE;
}
