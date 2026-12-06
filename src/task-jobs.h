/*
 * starter-core - task-jobs.h
 *
 * Domain task factories (plant / mysql / peer / debug notify) on STCoreTaskManager.
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef ST_CORE_TASK_JOBS_H_INCLUDED
#define ST_CORE_TASK_JOBS_H_INCLUDED

#include "internals.h"

G_BEGIN_DECLS
#define ST_CORE_TASK_RESOURCE_PLANT "plant"
#define ST_CORE_TASK_TIMEOUT_EVAL_MS 30000
#define ST_CORE_TASK_TIMEOUT_MYSQL_MS 10000
#define ST_CORE_TASK_TIMEOUT_NOTIFY_MS 5000
#define ST_CORE_TASK_TIMEOUT_SEED_MS 60000
#define ST_CORE_TASK_TIMEOUT_PEER_CONNECT_MS 30000
#define ST_CORE_TASK_TIMEOUT_PEER_PLANT_MS 30000
  gboolean st_core_task_jobs_submit_eval_rules (STCore * self,
						const gchar * id);
gboolean st_core_task_jobs_submit_store_history (STCore * self,
						 const gchar * name,
						 gdouble val, guint64 flags);
gboolean st_core_task_jobs_submit_store_stats (STCore * self,
					       STStats * stats);
gboolean st_core_task_jobs_submit_seed_peer_history (STCore * self,
						     STClient * client);
gboolean st_core_task_jobs_submit_debug_notify_vars (STCore * self,
						     const gchar * id);

/* mDNS / peer lifecycle (replaces starter-peer thread + idle marshal). */
gboolean st_core_task_jobs_submit_peer_connect (STCore * self,
						const gchar * name,
						const gchar * address,
						guint16 port);
gboolean st_core_task_jobs_submit_peer_remove (STCore * self,
					       const gchar * name);

/* GDestroyNotify for pending_clients hash values. */
void st_core_task_jobs_pending_client_free (gpointer data);

G_END_DECLS
#endif /* ST_CORE_TASK_JOBS_H_INCLUDED */
