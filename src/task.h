/*
 * starter-core - task.h
 *
 * Generic task unit for the core task manager (not part of libstarter-core).
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ST_CORE_TASK_H_INCLUDED
#define ST_CORE_TASK_H_INCLUDED

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS typedef enum
{
  ST_CORE_TASK_STATE_PENDING = 0,
  ST_CORE_TASK_STATE_RUNNING,
  ST_CORE_TASK_STATE_DONE,
  ST_CORE_TASK_STATE_FAILED,
  ST_CORE_TASK_STATE_CANCELLED,
  ST_CORE_TASK_STATE_TIMED_OUT
} STCoreTaskState;

#define ST_CORE_TYPE_TASK (st_core_task_get_type ())
G_DECLARE_FINAL_TYPE (STCoreTask, st_core_task, ST_CORE, TASK, GObject)
     typedef gboolean (*STCoreTaskExecuteFunc) (STCoreTask * task,
						gpointer user_data,
						GCancellable * cancellable,
						GError ** error);

/*
 * timeout_ms must be > 0. execute must be non-NULL.
 * Soft-fail: returns NULL and sets error on invalid args.
 */
     STCoreTask *st_core_task_new (guint timeout_ms,
				   STCoreTaskExecuteFunc execute,
				   gpointer user_data,
				   GDestroyNotify destroy_user_data,
				   GError ** error);

     guint64 st_core_task_get_id (STCoreTask * self);
     STCoreTaskState st_core_task_get_state (STCoreTask * self);
     guint st_core_task_get_timeout_ms (STCoreTask * self);
     GCancellable *st_core_task_get_cancellable (STCoreTask * self);

/* Dependencies: other task ids that must reach DONE before this can run. */
     void st_core_task_add_dependency (STCoreTask * self, guint64 dep_id);
     guint st_core_task_get_n_dependencies (STCoreTask * self);
     guint64 st_core_task_get_dependency (STCoreTask * self, guint index);

/* Exclusive named resources required while RUNNING (e.g. "plant"). */
     void st_core_task_add_resource (STCoreTask * self, const gchar * name);
     guint st_core_task_get_n_resources (STCoreTask * self);
     const gchar *st_core_task_get_resource (STCoreTask * self, guint index);

/* Internal helpers used by the task manager. */
     void st_core_task_set_id (STCoreTask * self, guint64 id);
     void st_core_task_set_state (STCoreTask * self, STCoreTaskState state);
     void st_core_task_set_deadline (STCoreTask * self, gint64 deadline_us);
     gint64 st_core_task_get_deadline (STCoreTask * self);
     gboolean st_core_task_run_execute (STCoreTask * self, GError ** error);

G_END_DECLS
#endif /* ST_CORE_TASK_H_INCLUDED */
