/*
 * starter-core - task-manager.h
 *
 * Global task pool: monotonic ids, scan min→next, generic workers.
 * Lives in starter-core src/ — not exported from libstarter-core.
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ST_CORE_TASK_MANAGER_H_INCLUDED
#define ST_CORE_TASK_MANAGER_H_INCLUDED

#include "task.h"

G_BEGIN_DECLS
#define ST_CORE_TYPE_TASK_MANAGER (st_core_task_manager_get_type ())
G_DECLARE_FINAL_TYPE (STCoreTaskManager, st_core_task_manager, ST_CORE,
		      TASK_MANAGER, GObject)
     STCoreTaskManager *st_core_task_manager_new (guint front_threads,
						  guint back_threads,
						  guint queue_depth,
						  GError ** error);

     gboolean st_core_task_manager_start (STCoreTaskManager * self,
					  GError ** error);
     void st_core_task_manager_stop (STCoreTaskManager * self);

/*
 * Assigns monotonic task_id, enforces timeout already set on task,
 * queues into the ordered pool. Takes a ref on success.
 */
     gboolean st_core_task_manager_submit (STCoreTaskManager * self,
					   STCoreTask * task,
					   GError ** error);

     guint st_core_task_manager_get_front_threads (STCoreTaskManager * self);
     guint st_core_task_manager_get_back_threads (STCoreTaskManager * self);
     guint st_core_task_manager_get_queue_depth (STCoreTaskManager * self);
     guint st_core_task_manager_get_pending_count (STCoreTaskManager * self);
     guint64 st_core_task_manager_get_timed_out_count (STCoreTaskManager *
						       self);

/*
 * Used by workers: claim lowest-id runnable task (refs it), or NULL if
 * none. Wait until submit/complete if empty/not runnable.
 */
     STCoreTask *st_core_task_manager_claim_next (STCoreTaskManager * self,
						  GCancellable *
						  worker_cancel);
     void st_core_task_manager_complete (STCoreTaskManager * self,
					 STCoreTask * task, gboolean ok,
					 const GError * error);
     void st_core_task_manager_wakeup (STCoreTaskManager * self);

G_END_DECLS
#endif /* ST_CORE_TASK_MANAGER_H_INCLUDED */
