/*
 * starter-core - task-worker.h
 *
 * Back-end worker GObject owned by STCoreTaskManager.
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ST_CORE_TASK_WORKER_H_INCLUDED
#define ST_CORE_TASK_WORKER_H_INCLUDED

#include "task-manager.h"

G_BEGIN_DECLS
#define ST_CORE_TYPE_TASK_WORKER (st_core_task_worker_get_type ())
G_DECLARE_FINAL_TYPE (STCoreTaskWorker, st_core_task_worker, ST_CORE,
		      TASK_WORKER, GObject)
     STCoreTaskWorker *st_core_task_worker_new (STCoreTaskManager * manager,
						guint index);

     gboolean st_core_task_worker_start (STCoreTaskWorker * self,
					 GError ** error);
     void st_core_task_worker_stop (STCoreTaskWorker * self);

G_END_DECLS
#endif /* ST_CORE_TASK_WORKER_H_INCLUDED */
