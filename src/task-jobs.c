/*
 * starter-core - task-jobs.c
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

#include "task-jobs.h"
#include "task-manager.h"

#include <string.h>

#ifdef ENABLE_DEBUG_SERVER
#include "debug-server.h"
#endif

typedef struct
{
  STCore *core;
  gchar *name;
  gchar *address;
  guint16 port;
  STClient *client;
  GCancellable *cancellable;
} PendingClient;

typedef struct
{
  STCore *core;
  gchar *id;			/* nullable → full apply */
} EvalJob;

typedef struct
{
  STCore *core;
  gchar *name;
  gdouble val;
  guint64 flags;
} HistoryJob;

typedef struct
{
  STCore *core;
  STStats *stats;
} StatsJob;

typedef struct
{
  STCore *core;
  STClient *client;
} SeedJob;

typedef struct
{
  STCore *core;
  gchar *name;
  gchar *address;
  guint16 port;
} PeerConnectJob;

typedef struct
{
  STCore *core;
  gchar *name;
} PeerNameJob;

#ifdef ENABLE_DEBUG_SERVER
typedef struct
{
  STCore *core;
  GDBusConnection *conn;
  gchar *id;
} NotifyJob;
#endif

static void
pending_client_free (PendingClient * pending)
{
  if (pending == NULL)
    return;

  if (pending->cancellable)
    g_cancellable_cancel (pending->cancellable);

  g_clear_object (&pending->cancellable);
  g_clear_object (&pending->client);
  g_free (pending->name);
  g_free (pending->address);
  g_free (pending);
}

void
st_core_task_jobs_pending_client_free (gpointer data)
{
  pending_client_free (data);
}

static void
eval_job_free (gpointer p)
{
  EvalJob *j = p;

  if (j == NULL)
    return;
  g_free (j->id);
  g_free (j);
}

static void
history_job_free (gpointer p)
{
  HistoryJob *j = p;

  if (j == NULL)
    return;
  g_free (j->name);
  g_free (j);
}

static void
stats_job_free (gpointer p)
{
  StatsJob *j = p;

  if (j == NULL)
    return;
  g_clear_object (&j->stats);
  g_free (j);
}

static void
seed_job_free (gpointer p)
{
  SeedJob *j = p;

  if (j == NULL)
    return;
  g_clear_object (&j->client);
  g_free (j);
}

static void
peer_connect_job_free (gpointer p)
{
  PeerConnectJob *j = p;

  if (j == NULL)
    return;
  g_free (j->name);
  g_free (j->address);
  g_free (j);
}

static void
peer_name_job_free (gpointer p)
{
  PeerNameJob *j = p;

  if (j == NULL)
    return;
  g_free (j->name);
  g_free (j);
}

#ifdef ENABLE_DEBUG_SERVER
static void
notify_job_free (gpointer p)
{
  NotifyJob *j = p;

  if (j == NULL)
    return;
  g_clear_object (&j->conn);
  g_free (j->id);
  g_free (j);
}
#endif

static gboolean
submit_task (STCore * self, STCoreTask * task, GError ** error)
{
  GError *local = NULL;

  if (self == NULL || self->task_manager == NULL || task == NULL)
    {
      g_clear_object (&task);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
			   "task manager not available");
      return FALSE;
    }

  if (!st_core_task_manager_submit (self->task_manager, task, &local))
    {
      LOGE ("task submit failed: %s", local ? local->message : "unknown");
      if (error)
	g_propagate_error (error, local);
      else
	g_clear_error (&local);
      g_object_unref (task);
      return FALSE;
    }

  g_object_unref (task);
  return TRUE;
}

static gboolean
exec_eval_rules (STCoreTask * task, gpointer user_data,
		 GCancellable * cancellable, GError ** error)
{
  EvalJob *j = user_data;
  STCore *self = j->core;

  (void) task;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

#ifdef ENABLE_DEBUG_SERVER
  if (self->debug && st_core_debug_intercept_apply (self->debug, j->id))
    return TRUE;
#endif

  if (!engine_apply
      (self->engine, self->all_inputs, self->all_outputs, j->id, error))
    return FALSE;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  if (j->id != NULL && j->id[0] != '\0')
    st_core_task_jobs_submit_debug_notify_vars (self, j->id);

  return TRUE;
}

static gboolean
exec_store_history (STCoreTask * task, gpointer user_data,
		    GCancellable * cancellable, GError ** error)
{
  HistoryJob *j = user_data;

  (void) task;
  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  return st_mysql_client_store_history (j->core->mysql, j->name, j->val,
					j->flags, error);
}

static gboolean
exec_store_stats (STCoreTask * task, gpointer user_data,
		  GCancellable * cancellable, GError ** error)
{
  StatsJob *j = user_data;

  (void) task;
  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  return st_mysql_client_store_stats (j->core->mysql, j->stats, error);
}

static gboolean
exec_seed_peer_history (STCoreTask * task, gpointer user_data,
			GCancellable * cancellable, GError ** error)
{
  SeedJob *j = user_data;
  STCore *self = j->core;
  STClient *client = j->client;
  const GPtrArray *inputs;
  const GPtrArray *outputs;
  guint i;

  (void) task;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  inputs = st_client_get_inputs (client);
  outputs = st_client_get_outputs (client);

  for (i = 0; i < inputs->len; i++)
    {
      const STInput *in = inputs->pdata[i];
      guint64 flags = st_input_get_flags (in);

      if (g_cancellable_is_cancelled (cancellable))
	break;
      if ((flags & ST_IO_FLAG_NO_HISTORY) != 0)
	continue;

      st_mysql_client_store_input_label (self->mysql, in, NULL);
      {
	gdouble db_val = st_mysql_client_get_last_history_value (self->mysql,
								 st_input_get_name
								 (in),
								 NULL);

	if (db_val != st_input_get_val (in))
	  {
	    GError *local = NULL;

	    if (!st_mysql_client_store_history
		(self->mysql, st_input_get_name (in),
		 st_input_get_val (in), st_input_get_flags (in), &local))
	      {
		LOGE ("error insert history: %s",
		      local ? local->message : "unknown error");
		g_clear_error (&local);
	      }
	  }
      }
    }

  for (i = 0; i < outputs->len; i++)
    {
      const STOutput *out = outputs->pdata[i];
      guint64 flags = st_output_get_flags (out);

      if (g_cancellable_is_cancelled (cancellable))
	break;
      if ((flags & ST_IO_FLAG_NO_HISTORY) != 0)
	continue;

      st_mysql_client_store_output_label (self->mysql, out, NULL);
      {
	gdouble db_val = st_mysql_client_get_last_history_value (self->mysql,
								 st_output_get_name
								 (out),
								 NULL);

	if (db_val != st_output_get_val (out))
	  {
	    GError *local = NULL;

	    if (!st_mysql_client_store_history
		(self->mysql, st_output_get_name (out),
		 st_output_get_val (out), st_output_get_flags (out), &local))
	      {
		LOGE ("error insert history: %s",
		      local ? local->message : "unknown error");
		g_clear_error (&local);
	      }
	  }
      }
    }

  return !g_cancellable_set_error_if_cancelled (cancellable, error);
}

#ifdef ENABLE_DEBUG_SERVER
static gboolean
exec_debug_notify_vars (STCoreTask * task, gpointer user_data,
			GCancellable * cancellable, GError ** error)
{
  NotifyJob *j = user_data;

  (void) task;
  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  if (j->core->debug == NULL || j->conn == NULL)
    return TRUE;

  st_core_debug_emit_vars_depending_on_to (j->core->debug, j->conn, j->id);
  return TRUE;
}
#endif

/* ---- peer hooks (I/O land on engine_context → submit more tasks) ---- */

static void
on_client_input_changed (STClient * client, STInput * in, gpointer user_data)
{
  (void) client;
  st_core_handle_input_changed (user_data, in);
}

static void
on_client_output_changed (STClient * client, STOutput * out,
			  gpointer user_data)
{
  (void) client;
  st_core_handle_output_changed (user_data, out);
}

static void
on_client_stats_changed (STClient * client, STStats * stats,
			 gpointer user_data)
{
  (void) client;
  st_core_handle_stats_changed (user_data, stats);
}

/* Forward decls for peer plant helpers used by hooks */
static gboolean exec_peer_io_refresh (STCoreTask * task, gpointer user_data,
				      GCancellable * cancellable,
				      GError ** error);
static gboolean exec_peer_ready (STCoreTask * task, gpointer user_data,
				 GCancellable * cancellable, GError ** error);
static gboolean exec_peer_remove (STCoreTask * task, gpointer user_data,
				  GCancellable * cancellable,
				  GError ** error);
static gboolean exec_peer_connect (STCoreTask * task, gpointer user_data,
				   GCancellable * cancellable,
				   GError ** error);

static void
on_client_io_list_changed (STClient * client, gboolean inputs_changed,
			   gboolean outputs_changed, gpointer user_data)
{
  STCore *self = user_data;
  const gchar *name = NULL;
  GHashTableIter iter;
  gpointer key, value;
  PeerNameJob *job;
  STCoreTask *task;
  GError *error = NULL;

  (void) inputs_changed;
  (void) outputs_changed;

  g_rec_mutex_lock (&self->peer_lock);
  g_hash_table_iter_init (&iter, self->clients);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      if (value == client)
	{
	  name = key;
	  break;
	}
    }
  job = g_new0 (PeerNameJob, 1);
  job->core = self;
  job->name = g_strdup (name);
  g_rec_mutex_unlock (&self->peer_lock);

  LOGI ("peer io-list-changed: %s inputs=%d outputs=%d",
	job->name ? job->name : "?", inputs_changed, outputs_changed);

  st_core_task_jobs_submit_seed_peer_history (self, client);

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_PEER_PLANT_MS,
		      exec_peer_io_refresh, job, peer_name_job_free, &error);
  if (task == NULL)
    {
      LOGE ("peer io-refresh task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      peer_name_job_free (job);
      return;
    }
  st_core_task_add_resource (task, ST_CORE_TASK_RESOURCE_PLANT);
  submit_task (self, task, NULL);
}

static void
on_client_disconnected (STClient * client, gboolean remote_vanished,
			gpointer user_data)
{
  STCore *self = user_data;
  GHashTableIter iter;
  gpointer key, value;
  gchar *name = NULL;

  (void) remote_vanished;

  g_rec_mutex_lock (&self->peer_lock);
  g_hash_table_iter_init (&iter, self->clients);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      if (value == client)
	{
	  name = g_strdup (key);
	  break;
	}
    }
  if (name == NULL && self->pending_clients != NULL)
    {
      g_hash_table_iter_init (&iter, self->pending_clients);
      while (g_hash_table_iter_next (&iter, &key, &value))
	{
	  PendingClient *pending = value;

	  if (pending->client == client)
	    {
	      name = g_strdup (pending->name);
	      break;
	    }
	}
    }
  g_rec_mutex_unlock (&self->peer_lock);

  if (name != NULL)
    {
      st_core_task_jobs_submit_peer_remove (self, name);
      g_free (name);
    }
}

static void
connect_client_hooks (STCore * self, STClient * client)
{
  st_client_set_notify_context (client, self->engine_context);

  g_signal_connect (client, "input-changed",
		    G_CALLBACK (on_client_input_changed), self);
  g_signal_connect (client, "output-changed",
		    G_CALLBACK (on_client_output_changed), self);
  g_signal_connect (client, "stats-changed",
		    G_CALLBACK (on_client_stats_changed), self);
  g_signal_connect (client, "io-list-changed",
		    G_CALLBACK (on_client_io_list_changed), self);
  g_signal_connect (client, "disconnected",
		    G_CALLBACK (on_client_disconnected), self);
}

static gboolean
exec_peer_io_refresh (STCoreTask * task, gpointer user_data,
		      GCancellable * cancellable, GError ** error)
{
  PeerNameJob *j = user_data;
  STCore *self = j->core;

  (void) task;
  (void) error;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  st_core_rebuild_io_maps (self);
  st_core_task_jobs_submit_eval_rules (self, NULL);
  return TRUE;
}

static gboolean
exec_peer_ready (STCoreTask * task, gpointer user_data,
		 GCancellable * cancellable, GError ** error)
{
  PeerNameJob *j = user_data;
  STCore *self = j->core;
  PendingClient *pending;
  const GPtrArray *inputs;
  const GPtrArray *outputs;

  (void) task;
  (void) error;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  if (self->pending_clients == NULL || j->name == NULL)
    return TRUE;

  g_rec_mutex_lock (&self->peer_lock);
  pending = g_hash_table_lookup (self->pending_clients, j->name);
  if (pending == NULL)
    {
      g_rec_mutex_unlock (&self->peer_lock);
      LOGD ("peer-ready: %s no longer pending", j->name);
      return TRUE;
    }

  g_hash_table_steal (self->pending_clients, j->name);
  g_hash_table_insert (self->clients, g_strdup (pending->name),
		       g_object_ref (pending->client));
  g_rec_mutex_unlock (&self->peer_lock);

  inputs = st_client_get_inputs (pending->client);
  outputs = st_client_get_outputs (pending->client);

  LOGI ("peer ready: %s", pending->name);
#ifdef ENABLE_DEBUG_SERVER
  if (self->debug)
    st_core_debug_emit_peer_changed (self->debug, pending->name,
				     pending->address, pending->port,
				     (guint) ST_CLIENT_STATE_READY, "ready");
#endif
  LOGD ("peer ready: %s inputs=%u outputs=%u", pending->name, inputs->len,
	outputs->len);

  st_core_task_jobs_submit_seed_peer_history (self, pending->client);
  st_core_rebuild_io_maps (self);
  st_core_task_jobs_submit_eval_rules (self, NULL);

  g_clear_object (&pending->cancellable);
  g_clear_object (&pending->client);
  g_free (pending->name);
  g_free (pending->address);
  g_free (pending);
  return TRUE;
}

static gboolean
exec_peer_remove (STCoreTask * task, gpointer user_data,
		  GCancellable * cancellable, GError ** error)
{
  PeerNameJob *j = user_data;
  STCore *self = j->core;
  gboolean touched = FALSE;

  (void) task;
  (void) error;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  if (j->name == NULL)
    return TRUE;

  g_rec_mutex_lock (&self->peer_lock);
  if (self->pending_clients != NULL
      && g_hash_table_contains (self->pending_clients, j->name))
    {
      PendingClient *pending =
	g_hash_table_lookup (self->pending_clients, j->name);

      LOGI ("peer removed (pending): %s", j->name);
#ifdef ENABLE_DEBUG_SERVER
      if (self->debug && pending)
	st_core_debug_emit_peer_changed (self->debug, j->name,
					 pending->address, pending->port,
					 (guint) ST_CLIENT_STATE_FAILED,
					 "removed");
#endif
      g_hash_table_remove (self->pending_clients, j->name);
      touched = TRUE;
#ifdef ENABLE_DEBUG_SERVER
      if (self->debug)
	st_core_debug_sync_plant_counts (self->debug);
#endif
    }

  if (self->clients != NULL && g_hash_table_contains (self->clients, j->name))
    {
      LOGI ("peer removed: %s", j->name);
#ifdef ENABLE_DEBUG_SERVER
      if (self->debug)
	st_core_debug_emit_peer_changed (self->debug, j->name, "", 0,
					 (guint) ST_CLIENT_STATE_FAILED,
					 "removed");
#endif
      g_hash_table_remove (self->clients, j->name);
      touched = TRUE;
    }
  g_rec_mutex_unlock (&self->peer_lock);

  if (touched && self->clients != NULL)
    {
      /* Rebuild if we may have removed a ready peer (or noop if only pending). */
      st_core_rebuild_io_maps (self);
      st_core_task_jobs_submit_eval_rules (self, NULL);
    }

  return TRUE;
}

static gboolean
exec_peer_connect (STCoreTask * task, gpointer user_data,
		   GCancellable * cancellable, GError ** error)
{
  PeerConnectJob *j = user_data;
  STCore *self = j->core;
  PendingClient *pending;
  GError *local = NULL;
  PeerNameJob *ready_job;
  STCoreTask *ready_task;

  (void) task;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return FALSE;

  if (j->name == NULL || j->address == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			   "peer connect missing name/address");
      return FALSE;
    }

  g_rec_mutex_lock (&self->peer_lock);
  if (g_hash_table_contains (self->clients, j->name)
      || g_hash_table_contains (self->pending_clients, j->name))
    {
      g_rec_mutex_unlock (&self->peer_lock);
      LOGD ("peer connect skipped (already known): %s", j->name);
      return TRUE;
    }

  pending = g_malloc0 (sizeof (PendingClient));
  pending->core = self;
  pending->name = g_strdup (j->name);
  pending->address = g_strdup (j->address);
  pending->port = j->port;
  pending->client = st_client_new ();
  if (self->auth_token != NULL && self->auth_token[0] != '\0')
    st_client_set_auth_token (pending->client, self->auth_token);
  pending->cancellable = g_cancellable_new ();
  connect_client_hooks (self, pending->client);

  g_hash_table_insert (self->pending_clients, g_strdup (j->name), pending);
  g_rec_mutex_unlock (&self->peer_lock);

#ifdef ENABLE_DEBUG_SERVER
  if (self->debug)
    {
      st_core_debug_sync_plant_counts (self->debug);
      st_core_debug_emit_peer_changed (self->debug, j->name, j->address,
				       j->port,
				       (guint) ST_CLIENT_STATE_PENDING,
				       "connecting");
    }
#endif

  LOGI ("peer connecting: %s", j->name);

  if (!st_client_start
      (pending->client, pending->address, pending->port, &local))
    {
      LOGE ("error starting client for service %s: %s", j->name,
	    local ? local->message : "unknown error");
#ifdef ENABLE_DEBUG_SERVER
      if (self->debug)
	st_core_debug_emit_peer_changed (self->debug, j->name, j->address,
					 j->port,
					 (guint) ST_CLIENT_STATE_FAILED,
					 "failed");
#endif
      g_rec_mutex_lock (&self->peer_lock);
      g_hash_table_remove (self->pending_clients, j->name);
      g_rec_mutex_unlock (&self->peer_lock);
      if (error)
	g_propagate_error (error, local);
      else
	g_clear_error (&local);
      return FALSE;
    }

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    {
      g_rec_mutex_lock (&self->peer_lock);
      g_hash_table_remove (self->pending_clients, j->name);
      g_rec_mutex_unlock (&self->peer_lock);
      return FALSE;
    }

  /* Still pending? (remove may have raced) */
  g_rec_mutex_lock (&self->peer_lock);
  if (!g_hash_table_contains (self->pending_clients, j->name))
    {
      g_rec_mutex_unlock (&self->peer_lock);
      LOGD ("peer connect finished but pending gone: %s", j->name);
      return TRUE;
    }
  g_rec_mutex_unlock (&self->peer_lock);

  ready_job = g_new0 (PeerNameJob, 1);
  ready_job->core = self;
  ready_job->name = g_strdup (j->name);
  ready_task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_PEER_PLANT_MS, exec_peer_ready,
		      ready_job, peer_name_job_free, &local);
  if (ready_task == NULL)
    {
      LOGE ("peer-ready task create failed: %s",
	    local ? local->message : "unknown");
      g_clear_error (&local);
      peer_name_job_free (ready_job);
      g_hash_table_remove (self->pending_clients, j->name);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
			   "peer-ready task create failed");
      return FALSE;
    }
  st_core_task_add_resource (ready_task, ST_CORE_TASK_RESOURCE_PLANT);
  return submit_task (self, ready_task, error);
}

gboolean
st_core_task_jobs_submit_eval_rules (STCore * self, const gchar * id)
{
  EvalJob *job;
  STCoreTask *task;
  GError *error = NULL;

  job = g_new0 (EvalJob, 1);
  job->core = self;
  job->id = g_strdup (id);

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_EVAL_MS, exec_eval_rules, job,
		      eval_job_free, &error);
  if (task == NULL)
    {
      LOGE ("eval task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      eval_job_free (job);
      return FALSE;
    }

  st_core_task_add_resource (task, ST_CORE_TASK_RESOURCE_PLANT);
  return submit_task (self, task, NULL);
}

gboolean
st_core_task_jobs_submit_store_history (STCore * self, const gchar * name,
					gdouble val, guint64 flags)
{
  HistoryJob *job;
  STCoreTask *task;
  GError *error = NULL;

  if (self == NULL || self->mysql == NULL)
    return TRUE;

  job = g_new0 (HistoryJob, 1);
  job->core = self;
  job->name = g_strdup (name);
  job->val = val;
  job->flags = flags;

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_MYSQL_MS, exec_store_history, job,
		      history_job_free, &error);
  if (task == NULL)
    {
      LOGE ("history task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      history_job_free (job);
      return FALSE;
    }

  return submit_task (self, task, NULL);
}

gboolean
st_core_task_jobs_submit_store_stats (STCore * self, STStats * stats)
{
  StatsJob *job;
  STCoreTask *task;
  GError *error = NULL;

  if (self == NULL || self->mysql == NULL)
    return TRUE;

  job = g_new0 (StatsJob, 1);
  job->core = self;
  job->stats = g_object_ref (stats);

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_MYSQL_MS, exec_store_stats, job,
		      stats_job_free, &error);
  if (task == NULL)
    {
      LOGE ("stats task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      stats_job_free (job);
      return FALSE;
    }

  return submit_task (self, task, NULL);
}

gboolean
st_core_task_jobs_submit_seed_peer_history (STCore * self, STClient * client)
{
  SeedJob *job;
  STCoreTask *task;
  GError *error = NULL;

  if (self == NULL || self->mysql == NULL || client == NULL)
    return TRUE;

  job = g_new0 (SeedJob, 1);
  job->core = self;
  job->client = g_object_ref (client);

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_SEED_MS, exec_seed_peer_history,
		      job, seed_job_free, &error);
  if (task == NULL)
    {
      LOGE ("seed task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      seed_job_free (job);
      return FALSE;
    }

  return submit_task (self, task, NULL);
}

gboolean
st_core_task_jobs_submit_debug_notify_vars (STCore * self, const gchar * id)
{
#ifdef ENABLE_DEBUG_SERVER
  GPtrArray *conns;
  guint i;

  if (self == NULL || self->debug == NULL || id == NULL || id[0] == '\0')
    return TRUE;

  conns = st_core_debug_dup_connections (self->debug);
  if (conns == NULL)
    return TRUE;

  for (i = 0; i < conns->len; i++)
    {
      NotifyJob *job;
      STCoreTask *task;
      GError *error = NULL;

      job = g_new0 (NotifyJob, 1);
      job->core = self;
      job->conn = g_object_ref (conns->pdata[i]);
      job->id = g_strdup (id);

      task =
	st_core_task_new (ST_CORE_TASK_TIMEOUT_NOTIFY_MS,
			  exec_debug_notify_vars, job, notify_job_free,
			  &error);
      if (task == NULL)
	{
	  LOGE ("notify task create failed: %s",
		error ? error->message : "unknown");
	  g_clear_error (&error);
	  notify_job_free (job);
	  continue;
	}
      submit_task (self, task, NULL);
    }

  g_ptr_array_unref (conns);
#else
  (void) self;
  (void) id;
#endif
  return TRUE;
}

gboolean
st_core_task_jobs_submit_peer_connect (STCore * self, const gchar * name,
				       const gchar * address, guint16 port)
{
  PeerConnectJob *job;
  STCoreTask *task;
  GError *error = NULL;

  job = g_new0 (PeerConnectJob, 1);
  job->core = self;
  job->name = g_strdup (name);
  job->address = g_strdup (address);
  job->port = port;

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_PEER_CONNECT_MS, exec_peer_connect,
		      job, peer_connect_job_free, &error);
  if (task == NULL)
    {
      LOGE ("peer-connect task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      peer_connect_job_free (job);
      return FALSE;
    }

  return submit_task (self, task, NULL);
}

gboolean
st_core_task_jobs_submit_peer_remove (STCore * self, const gchar * name)
{
  PeerNameJob *job;
  STCoreTask *task;
  GError *error = NULL;

  job = g_new0 (PeerNameJob, 1);
  job->core = self;
  job->name = g_strdup (name);

  task =
    st_core_task_new (ST_CORE_TASK_TIMEOUT_PEER_PLANT_MS, exec_peer_remove,
		      job, peer_name_job_free, &error);
  if (task == NULL)
    {
      LOGE ("peer-remove task create failed: %s",
	    error ? error->message : "unknown");
      g_clear_error (&error);
      peer_name_job_free (job);
      return FALSE;
    }

  st_core_task_add_resource (task, ST_CORE_TASK_RESOURCE_PLANT);
  return submit_task (self, task, NULL);
}
