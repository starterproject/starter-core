/*
 * libstarter-core - mysql-client.c
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <https://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>

#include <glib.h>
#include <glib/gprintf.h>

#include <mysql/mysql.h>

#include <starter/defs.h>
#include <starter/error.h>
#include <starter/input.h>
#include <starter/output.h>
#include <starter/mysql-client.h>

#include "internals.h"

#define ST_MYSQL_CLIENT_TIMEOUT_MS 5
#define ST_MYSQL_CLIENT_DEFAULT_QUEUE 1024

typedef enum
{
  SIGNAL_STATE_CHANGED,
  SIGNAL_CONNECTED,
  SIGNAL_DISCONNECTED,
  SIGNAL_CONNECTION_FAILED,
  SIGNAL_QUERY_FAILED,
  SIGNAL_HISTORY_STORED,
  SIGNAL_STATS_STORED,
  SIGNAL_LABEL_STORED,
  N_SIGNALS
} STMYSQLClientSignal;

static guint st_mysql_client_signals[N_SIGNALS];

typedef enum
{
  JOB_QUIT = 0,
  JOB_HISTORY,
  JOB_STATS,
  JOB_LABEL
} MysqlJobKind;

typedef struct
{
  MysqlJobKind kind;
  gchar *name;
  gchar *description;
  gchar *label_type;
  gchar *source;
  gdouble value;
  guint64 flags;
  STUnit unit;
  gdouble min;
  gdouble max;
  gdouble step;
  STStatsEntry vmsize;
  STStatsEntry vmrss;
  STStatsEntry vmswap;
  STStatsEntry io_read;
  STStatsEntry io_write;
  STStatsEntry priority;
  STStatsEntry threads;
  STStatsEntry icswitch;
  STStatsEntry cpu;
} MysqlJob;

typedef struct
{
  GRecMutex lock;
  GMainContext *notify_context;
  MYSQL *handle;
  gboolean connected;
  STMYSQLClientState state;
  gboolean disposing;

  gchar *source;
  gchar *db_name;
  gchar *host;
  gchar *user;
  gchar *pass;
  guint16 port;

  GAsyncQueue *queue;
  GMutex queue_mutex;
  GThread *worker;
  guint max_queue_depth;
  guint queue_depth;
} STMYSQLClientPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (STMYSQLClient, st_mysql_client, G_TYPE_OBJECT)
#define ST_MYSQL_CLIENT_GET_PRIVATE(obj) \
  ((STMYSQLClientPrivate *) st_mysql_client_get_instance_private (ST_MYSQL_CLIENT (obj)))
     typedef struct
     {
       STMYSQLClient *self;
       guint signal_id;
       STMYSQLClientState state;
       gchar *text;
       gchar *text2;
       gdouble value;
       guint64 flags;
     } MysqlEmitJob;

     static void mysql_job_free (MysqlJob * job);
     static gboolean mysql_ensure_connected_locked (STMYSQLClient * self,
						    GError ** error);
     static gboolean mysql_perform_query_locked (STMYSQLClient * self,
						 const char *q,
						 const char *op,
						 GError ** error);

     static GMainContext *ref_default_notify_context (void)
{
  GMainContext *ctx = g_main_context_ref_thread_default ();

  if (ctx == NULL)
    ctx = g_main_context_ref (g_main_context_default ());
  return ctx;
}

static GMainContext *
mysql_notify_context (STMYSQLClientPrivate * priv)
{
  return priv->notify_context != NULL
    ? priv->notify_context : g_main_context_default ();
}

static void
mysql_emit_do (STMYSQLClient * self, guint signal_id,
	       STMYSQLClientState state, const gchar * text,
	       const gchar * text2, gdouble value, guint64 flags)
{
  switch (signal_id)
    {
    case SIGNAL_STATE_CHANGED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_STATE_CHANGED], 0,
		     state);
      break;
    case SIGNAL_CONNECTED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_CONNECTED], 0);
      break;
    case SIGNAL_DISCONNECTED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_DISCONNECTED], 0);
      break;
    case SIGNAL_CONNECTION_FAILED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_CONNECTION_FAILED],
		     0, text != NULL ? text : "");
      break;
    case SIGNAL_QUERY_FAILED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_QUERY_FAILED], 0,
		     text != NULL ? text : "", text2 != NULL ? text2 : "");
      break;
    case SIGNAL_HISTORY_STORED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_HISTORY_STORED], 0,
		     text != NULL ? text : "", value, flags);
      break;
    case SIGNAL_STATS_STORED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_STATS_STORED], 0,
		     text != NULL ? text : "");
      break;
    case SIGNAL_LABEL_STORED:
      g_signal_emit (self, st_mysql_client_signals[SIGNAL_LABEL_STORED], 0,
		     text != NULL ? text : "", text2 != NULL ? text2 : "");
      break;
    default:
      break;
    }
}

static gboolean
mysql_emit_idle (gpointer user_data)
{
  MysqlEmitJob *job = user_data;

  mysql_emit_do (job->self, job->signal_id, job->state, job->text, job->text2,
		 job->value, job->flags);
  g_object_unref (job->self);
  g_free (job->text);
  g_free (job->text2);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static void
mysql_emit_signal_full (STMYSQLClient * self, guint signal_id,
			STMYSQLClientState state, const gchar * text,
			const gchar * text2, gdouble value, guint64 flags)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  GMainContext *ctx;

  if (priv->disposing)
    return;

  ctx = mysql_notify_context (priv);
  if (g_main_context_is_owner (ctx))
    {
      mysql_emit_do (self, signal_id, state, text, text2, value, flags);
      return;
    }

  {
    MysqlEmitJob *job = g_new0 (MysqlEmitJob, 1);

    job->self = g_object_ref (self);
    job->signal_id = signal_id;
    job->state = state;
    job->text = text != NULL ? g_strdup (text) : NULL;
    job->text2 = text2 != NULL ? g_strdup (text2) : NULL;
    job->value = value;
    job->flags = flags;
    g_main_context_invoke (ctx, mysql_emit_idle, job);
  }
}

static void
mysql_set_state_locked (STMYSQLClient * self, STMYSQLClientState state)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  STMYSQLClientState prev = priv->state;

  if (prev == state)
    return;
  priv->state = state;
  g_rec_mutex_unlock (&priv->lock);
  mysql_emit_signal_full (self, SIGNAL_STATE_CHANGED, state, NULL, NULL, 0,
			  0);
  g_rec_mutex_lock (&priv->lock);
}

static void
mysql_apply_timeouts (MYSQL * handle)
{
  unsigned int timeout = ST_MYSQL_CLIENT_TIMEOUT_MS;

  mysql_options (handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  mysql_options (handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  mysql_options (handle, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
#ifdef HAVE_MYSQL_OPT_RECONNECT
  {
    int reconnect = 1;

    mysql_options (handle, MYSQL_OPT_RECONNECT, &reconnect);
  }
#endif
}

static void
mysql_close_handle_locked (STMYSQLClientPrivate * priv)
{
  if (priv->handle != NULL)
    {
      mysql_close (priv->handle);
      priv->handle = NULL;
    }
  priv->connected = FALSE;
}

static gboolean
mysql_select_db_locked (STMYSQLClient * self, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  const gchar *msg;

  if (priv->handle == NULL || !priv->connected)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM, "not connected");
      return FALSE;
    }

  if (mysql_select_db (priv->handle, priv->db_name) != 0)
    {
      msg = mysql_error (priv->handle);
      g_set_error (error, ST_ERROR, ST_ERROR_SYSTEM, "%s",
		   msg != NULL ? msg : "select db failed");
      LOGE ("error selecting database %s: %s", priv->db_name,
	    msg != NULL ? msg : "?");
      return FALSE;
    }

  return TRUE;
}

static gboolean
mysql_real_connect_locked (STMYSQLClient * self, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  mysql_close_handle_locked (priv);
  mysql_set_state_locked (self, ST_MYSQL_CLIENT_STATE_CONNECTING);

  priv->handle = mysql_init (NULL);
  if (priv->handle == NULL)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM,
			   "mysql_init failed");
      mysql_set_state_locked (self, ST_MYSQL_CLIENT_STATE_FAILED);
      return FALSE;
    }

  mysql_apply_timeouts (priv->handle);

  /* Connect without selecting a schema so CREATE DATABASE can run first. */
  if (mysql_real_connect (priv->handle, priv->host, priv->user, priv->pass,
			  NULL, priv->port, NULL, 0) == NULL)
    {
      const gchar *msg = mysql_error (priv->handle);

      g_set_error (error, ST_ERROR, ST_ERROR_SYSTEM, "%s",
		   msg != NULL ? msg : "connect failed");
      LOGE ("error connecting to %s:%u: %s", priv->host, priv->port,
	    msg != NULL ? msg : "?");
      mysql_close_handle_locked (priv);
      mysql_set_state_locked (self, ST_MYSQL_CLIENT_STATE_FAILED);
      return FALSE;
    }

  priv->connected = TRUE;
  mysql_set_state_locked (self, ST_MYSQL_CLIENT_STATE_READY);
  return TRUE;
}

static gboolean
mysql_ensure_connected_locked (STMYSQLClient * self, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  gboolean was_ready;

  if (priv->handle != NULL && priv->connected
      && mysql_ping (priv->handle) == 0)
    return TRUE;

  was_ready = (priv->state == ST_MYSQL_CLIENT_STATE_READY);
  if (was_ready)
    {
      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (self, SIGNAL_DISCONNECTED, 0, NULL, NULL, 0, 0);
      g_rec_mutex_lock (&priv->lock);
    }

  if (!mysql_real_connect_locked (self, error))
    {
      gchar *msg = error != NULL && *error != NULL
	? g_strdup ((*error)->message) : g_strdup ("ensure connect failed");

      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (self, SIGNAL_CONNECTION_FAILED, 0, msg, NULL, 0,
			      0);
      g_rec_mutex_lock (&priv->lock);
      g_free (msg);
      return FALSE;
    }

  if (!mysql_select_db_locked (self, error))
    {
      mysql_close_handle_locked (priv);
      mysql_set_state_locked (self, ST_MYSQL_CLIENT_STATE_FAILED);
      return FALSE;
    }

  g_rec_mutex_unlock (&priv->lock);
  mysql_emit_signal_full (self, SIGNAL_CONNECTED, 0, NULL, NULL, 0, 0);
  g_rec_mutex_lock (&priv->lock);
  return TRUE;
}

static gchar *
mysql_escape_locked (STMYSQLClient * self, const gchar * raw)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  gsize len;
  gchar *out;
  unsigned long written;

  if (raw == NULL)
    return g_strdup ("");
  if (priv->handle == NULL)
    return g_strdup (raw);

  len = strlen (raw);
  out = g_malloc (len * 2 + 1);
  written =
    mysql_real_escape_string (priv->handle, out, raw, (unsigned long) len);
  (void) written;
  return out;
}

static gboolean
mysql_query_locked (STMYSQLClient * self, const char *q, const char *op,
		    GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  if (priv->handle == NULL || !priv->connected)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM, "not connected");
      return FALSE;
    }

  if (mysql_query (priv->handle, q) != 0)
    {
      const gchar *msg = mysql_error (priv->handle);

      LOGE ("MySQL query failed (%s): %s", op != NULL ? op : "?",
	    msg != NULL ? msg : "?");
      LOGD ("failed SQL: %s", q);
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE, "%s",
		   msg != NULL ? msg : "query failed");
      return FALSE;
    }

  return TRUE;
}

static gboolean
mysql_perform_query_locked (STMYSQLClient * self, const char *q,
			    const char *op, GError ** error)
{
  if (!mysql_ensure_connected_locked (self, error))
    return FALSE;

  return mysql_query_locked (self, q, op, error);
}

static gboolean
mysql_ensure_schema_locked (STMYSQLClient * self, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  gchar *sql;
  gboolean ok;

  /* db_name already validated (alphanumeric + underscore). */
  sql =
    g_strdup_printf ("CREATE DATABASE IF NOT EXISTS `%s` "
		     "CHARACTER SET utf8mb4", priv->db_name);
  ok = mysql_query_locked (self, sql, "ensure-schema-database", error);
  g_free (sql);
  if (!ok)
    return FALSE;

  if (!mysql_select_db_locked (self, error))
    return FALSE;

  sql = g_strdup ("CREATE TABLE IF NOT EXISTS labels ("
		  "id INT NOT NULL AUTO_INCREMENT,"
		  "name VARCHAR(100) NOT NULL UNIQUE,"
		  "description TEXT NOT NULL,"
		  "type VARCHAR(50) NOT NULL,"
		  "unit INT NOT NULL,"
		  "min DOUBLE NOT NULL,"
		  "max DOUBLE NOT NULL,"
		  "step DOUBLE NOT NULL,"
		  "PRIMARY KEY (id),"
		  "INDEX idx_labels_type (type)"
		  ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
  ok = mysql_query_locked (self, sql, "ensure-schema-labels", error);
  g_free (sql);
  if (!ok)
    return FALSE;

  sql = g_strdup ("CREATE TABLE IF NOT EXISTS history ("
		  "id BIGINT NOT NULL AUTO_INCREMENT,"
		  "timestamp DATETIME(3) NOT NULL "
		  "DEFAULT CURRENT_TIMESTAMP(3),"
		  "source VARCHAR(100) NOT NULL,"
		  "label_id INT NOT NULL,"
		  "value DOUBLE NOT NULL,"
		  "flags BIGINT UNSIGNED NOT NULL,"
		  "PRIMARY KEY (id),"
		  "FOREIGN KEY (label_id) REFERENCES labels(id),"
		  "INDEX idx_label_time (label_id, timestamp),"
		  "INDEX idx_history_source (source)"
		  ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
  ok = mysql_query_locked (self, sql, "ensure-schema-history", error);
  g_free (sql);
  if (!ok)
    return FALSE;

  sql = g_strdup ("CREATE TABLE IF NOT EXISTS stats ("
		  "id INTEGER PRIMARY KEY AUTO_INCREMENT,"
		  "service_name VARCHAR(100) NOT NULL UNIQUE,"
		  "updated_at TIMESTAMP NOT NULL "
		  "DEFAULT CURRENT_TIMESTAMP,"
		  "vmsize_min REAL NOT NULL,"
		  "vmsize_max REAL NOT NULL,"
		  "vmsize_last REAL NOT NULL,"
		  "vmrss_min REAL NOT NULL,"
		  "vmrss_max REAL NOT NULL,"
		  "vmrss_last REAL NOT NULL,"
		  "vmswap_min REAL NOT NULL,"
		  "vmswap_max REAL NOT NULL,"
		  "vmswap_last REAL NOT NULL,"
		  "io_read_min REAL NOT NULL,"
		  "io_read_max REAL NOT NULL,"
		  "io_read_last REAL NOT NULL,"
		  "io_write_min REAL NOT NULL,"
		  "io_write_max REAL NOT NULL,"
		  "io_write_last REAL NOT NULL,"
		  "cpu_min REAL NOT NULL,"
		  "cpu_max REAL NOT NULL,"
		  "cpu_last REAL NOT NULL,"
		  "icswitch_min REAL NOT NULL,"
		  "icswitch_max REAL NOT NULL,"
		  "icswitch_last REAL NOT NULL,"
		  "priority_min REAL NOT NULL,"
		  "priority_max REAL NOT NULL,"
		  "priority_last REAL NOT NULL,"
		  "threads_min REAL NOT NULL,"
		  "threads_max REAL NOT NULL,"
		  "threads_last REAL NOT NULL,"
		  "INDEX idx_service_name (service_name)"
		  ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
  ok = mysql_query_locked (self, sql, "ensure-schema-stats", error);
  g_free (sql);
  if (!ok)
    return FALSE;

  sql = g_strdup ("CREATE TABLE IF NOT EXISTS health_checks ("
		  "id INT NOT NULL AUTO_INCREMENT,"
		  "check_id VARCHAR(64) NOT NULL,"
		  "category VARCHAR(64) NOT NULL,"
		  "display_name VARCHAR(128) NOT NULL,"
		  "ok TINYINT(1) NOT NULL,"
		  "message TEXT,"
		  "checked_at TIMESTAMP NOT NULL "
		  "DEFAULT CURRENT_TIMESTAMP "
		  "ON UPDATE CURRENT_TIMESTAMP,"
		  "sort_order INT NOT NULL DEFAULT 0,"
		  "PRIMARY KEY (id),"
		  "UNIQUE KEY uq_health_check_id (check_id),"
		  "INDEX idx_health_category (category),"
		  "INDEX idx_health_sort (sort_order)"
		  ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
  ok = mysql_query_locked (self, sql, "ensure-schema-health-checks", error);
  g_free (sql);
  return ok;
}

static void
mysql_job_free (MysqlJob * job)
{
  if (job == NULL)
    return;
  g_free (job->name);
  g_free (job->description);
  g_free (job->label_type);
  g_free (job->source);
  g_free (job);
}

static gboolean
mysql_enqueue (STMYSQLClient * self, MysqlJob * job, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  g_mutex_lock (&priv->queue_mutex);
  if (priv->disposing || priv->queue == NULL)
    {
      g_mutex_unlock (&priv->queue_mutex);
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM,
			   "mysql client is disposing");
      mysql_job_free (job);
      return FALSE;
    }

  if (priv->queue_depth >= priv->max_queue_depth)
    {
      g_mutex_unlock (&priv->queue_mutex);
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM,
			   "mysql write queue full");
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "queue-full",
			      "mysql write queue full", 0, 0);
      mysql_job_free (job);
      return FALSE;
    }

  priv->queue_depth++;
  g_async_queue_push (priv->queue, job);
  g_mutex_unlock (&priv->queue_mutex);
  return TRUE;
}

static void
mysql_run_history_job (STMYSQLClient * self, MysqlJob * job)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  GError *error = NULL;
  gchar *esc_source;
  gchar *esc_name;
  GString *s;
  gboolean ok;

  g_rec_mutex_lock (&priv->lock);
  if (!mysql_ensure_connected_locked (self, &error))
    {
      gchar *msg = error != NULL ? g_strdup (error->message)
	: g_strdup ("not connected");

      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "store-history",
			      msg, 0, 0);
      g_free (msg);
      g_clear_error (&error);
      return;
    }

  esc_source = mysql_escape_locked (self, job->source);
  esc_name = mysql_escape_locked (self, job->name);
  s = g_string_new (NULL);
  g_string_printf (s,
		   "INSERT INTO %s.history (source,label_id,value,flags) VALUES('%s',(SELECT id FROM labels WHERE name='%s'),%lf,%"
		   PRIu64 ");", priv->db_name, esc_source, esc_name,
		   job->value, job->flags);
  ok = mysql_perform_query_locked (self, s->str, "store-history", &error);
  g_rec_mutex_unlock (&priv->lock);

  if (ok)
    mysql_emit_signal_full (self, SIGNAL_HISTORY_STORED, 0, job->name, NULL,
			    job->value, job->flags);
  else
    {
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "store-history",
			      error != NULL ? error->message : "query failed",
			      0, 0);
      g_clear_error (&error);
    }

  g_free (esc_source);
  g_free (esc_name);
  g_string_free (s, TRUE);
}

static void
mysql_run_label_job (STMYSQLClient * self, MysqlJob * job)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  GError *error = NULL;
  gchar *esc_name;
  gchar *esc_descr;
  GString *s;
  gboolean ok;

  g_rec_mutex_lock (&priv->lock);
  if (!mysql_ensure_connected_locked (self, &error))
    {
      gchar *msg = error != NULL ? g_strdup (error->message)
	: g_strdup ("not connected");

      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "store-label",
			      msg, 0, 0);
      g_free (msg);
      g_clear_error (&error);
      return;
    }

  esc_name = mysql_escape_locked (self, job->name);
  esc_descr = mysql_escape_locked (self, job->description);
  s = g_string_new (NULL);
  g_string_printf (s,
		   "INSERT INTO %1$s.labels (name,description,type,unit,min,max,step) "
		   " VALUES ('%2$s','%7$s','%8$s',%3$u,%4$lf,%5$lf,%6$lf)"
		   " ON DUPLICATE KEY UPDATE"
		   " description = '%7$s',"
		   " type = '%8$s',"
		   " unit = %3$u,"
		   " min = %4$lf,"
		   " max = %5$lf,"
		   " step = %6$lf;",
		   priv->db_name, esc_name, job->unit, job->min, job->max,
		   job->step, esc_descr, job->label_type);
  ok = mysql_perform_query_locked (self, s->str, "store-label", &error);
  g_rec_mutex_unlock (&priv->lock);

  if (ok)
    mysql_emit_signal_full (self, SIGNAL_LABEL_STORED, 0, job->name,
			    job->label_type, 0, 0);
  else
    {
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "store-label",
			      error != NULL ? error->message : "query failed",
			      0, 0);
      g_clear_error (&error);
    }

  g_free (esc_name);
  g_free (esc_descr);
  g_string_free (s, TRUE);
}

static void
mysql_run_stats_job (STMYSQLClient * self, MysqlJob * job)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  GError *error = NULL;
  gchar *esc_name;
  GString *s;
  gboolean ok;

  g_rec_mutex_lock (&priv->lock);
  if (!mysql_ensure_connected_locked (self, &error))
    {
      gchar *msg = error != NULL ? g_strdup (error->message)
	: g_strdup ("not connected");

      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "store-stats",
			      msg, 0, 0);
      g_free (msg);
      g_clear_error (&error);
      return;
    }

  esc_name = mysql_escape_locked (self, job->name);
  s = g_string_new (NULL);
  g_string_printf (s,
		   "INSERT INTO %s.stats (service_name, "
		   "  vmsize_min,vmsize_max,vmsize_last, "
		   "  vmrss_min,vmrss_max,vmrss_last, "
		   "  vmswap_min,vmswap_max,vmswap_last, "
		   "  io_read_min,io_read_max,io_read_last, "
		   "  io_write_min,io_write_max,io_write_last, "
		   "  cpu_min,cpu_max,cpu_last, "
		   "  icswitch_min,icswitch_max,icswitch_last, "
		   "  priority_min,priority_max,priority_last, "
		   "  threads_min,threads_max,threads_last) "
		   "VALUES('%s', "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf, "
		   "  %lf,%lf,%lf) "
		   "ON DUPLICATE KEY UPDATE "
		   "  updated_at=NOW(), "
		   "  vmsize_min=VALUES(vmsize_min), vmsize_max=VALUES(vmsize_max), vmsize_last=VALUES(vmsize_last), "
		   "  vmrss_min=VALUES(vmrss_min), vmrss_max=VALUES(vmrss_max), vmrss_last=VALUES(vmrss_last), "
		   "  vmswap_min=VALUES(vmswap_min), vmswap_max=VALUES(vmswap_max), vmswap_last=VALUES(vmswap_last), "
		   "  io_read_min=VALUES(io_read_min), io_read_max=VALUES(io_read_max), io_read_last=VALUES(io_read_last), "
		   "  io_write_min=VALUES(io_write_min), io_write_max=VALUES(io_write_max), io_write_last=VALUES(io_write_last), "
		   "  cpu_min=VALUES(cpu_min), cpu_max=VALUES(cpu_max), cpu_last=VALUES(cpu_last), "
		   "  icswitch_min=VALUES(icswitch_min), icswitch_max=VALUES(icswitch_max), icswitch_last=VALUES(icswitch_last), "
		   "  priority_min=VALUES(priority_min), priority_max=VALUES(priority_max), priority_last=VALUES(priority_last), "
		   "  threads_min=VALUES(threads_min), threads_max=VALUES(threads_max), threads_last=VALUES(threads_last);",
		   priv->db_name, esc_name,
		   job->vmsize.min, job->vmsize.max, job->vmsize.last,
		   job->vmrss.min, job->vmrss.max, job->vmrss.last,
		   job->vmswap.min, job->vmswap.max, job->vmswap.last,
		   job->io_read.min, job->io_read.max, job->io_read.last,
		   job->io_write.min, job->io_write.max, job->io_write.last,
		   job->cpu.min, job->cpu.max, job->cpu.last,
		   job->icswitch.min, job->icswitch.max, job->icswitch.last,
		   job->priority.min, job->priority.max, job->priority.last,
		   job->threads.min, job->threads.max, job->threads.last);
  ok = mysql_perform_query_locked (self, s->str, "store-stats", &error);
  g_rec_mutex_unlock (&priv->lock);

  if (ok)
    mysql_emit_signal_full (self, SIGNAL_STATS_STORED, 0, job->name, NULL, 0,
			    0);
  else
    {
      mysql_emit_signal_full (self, SIGNAL_QUERY_FAILED, 0, "store-stats",
			      error != NULL ? error->message : "query failed",
			      0, 0);
      g_clear_error (&error);
    }

  g_free (esc_name);
  g_string_free (s, TRUE);
}

static gpointer
mysql_worker_thread (gpointer data)
{
  STMYSQLClient *self = data;
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  for (;;)
    {
      MysqlJob *job = g_async_queue_pop (priv->queue);

      if (job == NULL || job->kind == JOB_QUIT)
	{
	  mysql_job_free (job);
	  break;
	}

      switch (job->kind)
	{
	case JOB_HISTORY:
	  mysql_run_history_job (self, job);
	  break;
	case JOB_LABEL:
	  mysql_run_label_job (self, job);
	  break;
	case JOB_STATS:
	  mysql_run_stats_job (self, job);
	  break;
	default:
	  break;
	}
      mysql_job_free (job);

      /* Count in-flight until completion so a blocked query still fills the bound. */
      g_mutex_lock (&priv->queue_mutex);
      if (priv->queue_depth > 0)
	priv->queue_depth--;
      g_mutex_unlock (&priv->queue_mutex);
    }

  return NULL;
}

static void
mysql_start_worker (STMYSQLClient * self)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  priv->queue = g_async_queue_new ();
  priv->worker =
    g_thread_new ("st-mysql-worker", mysql_worker_thread,
		  g_object_ref (self));
}

static void
mysql_stop_worker (STMYSQLClient * self)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  MysqlJob *quit;

  if (priv->queue == NULL)
    return;

  quit = g_new0 (MysqlJob, 1);
  quit->kind = JOB_QUIT;
  g_async_queue_push (priv->queue, quit);

  if (priv->worker != NULL)
    {
      g_thread_join (priv->worker);
      priv->worker = NULL;
      g_object_unref (self);
    }

  /* Drain any leftover jobs. */
  for (;;)
    {
      MysqlJob *job = g_async_queue_try_pop (priv->queue);

      if (job == NULL)
	break;
      mysql_job_free (job);
    }

  g_async_queue_unref (priv->queue);
  priv->queue = NULL;
  priv->queue_depth = 0;
}

gboolean
st_mysql_client_validate_db_name (const gchar * name, GError ** error)
{
  gsize len;
  const gchar *p;

  if (name == NULL)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "database name is required");
      return FALSE;
    }

  if (name[0] == '\0')
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "database name is empty");
      return FALSE;
    }

  len = strlen (name);
  if (len > 64)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "database name too long");
      return FALSE;
    }

  if (!g_ascii_isalpha ((guchar) name[0]) && name[0] != '_')
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "invalid database name");
      return FALSE;
    }

  for (p = name + 1; *p != '\0'; p++)
    {
      if (!g_ascii_isalnum ((guchar) * p) && *p != '_')
	{
	  g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		       "invalid database name");
	  return FALSE;
	}
    }

  return TRUE;
}

gboolean
st_mysql_client_ensure_schema (STMYSQLClient * self, GError ** error)
{
  STMYSQLClientPrivate *priv;
  gboolean ok;

  g_return_val_if_fail (ST_IS_MYSQL_CLIENT (self), FALSE);

  priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  ok = mysql_ensure_schema_locked (self, error);
  if (!ok)
    {
      mysql_close_handle_locked (priv);
      mysql_set_state_locked (self, ST_MYSQL_CLIENT_STATE_FAILED);
    }
  g_rec_mutex_unlock (&priv->lock);
  return ok;
}

STMYSQLClient *
st_mysql_client_new (const gchar * source, const gchar * host, guint16 port,
		     const char *user, const gchar * pass,
		     const gchar * db_name, GError ** error)
{
  STMYSQLClient *client;
  STMYSQLClientPrivate *priv;
  GError *local_error = NULL;

  if (!st_mysql_client_validate_db_name (db_name, error))
    return NULL;

  client = g_object_new (ST_TYPE_MYSQL_CLIENT, NULL);
  priv = ST_MYSQL_CLIENT_GET_PRIVATE (client);

  priv->source = g_strdup (source != NULL ? source : "");
  priv->db_name = g_strdup (db_name);
  priv->host = g_strdup (host != NULL ? host : "127.0.0.1");
  priv->user = g_strdup (user != NULL ? user : "");
  priv->pass = g_strdup (pass != NULL ? pass : "");
  priv->port = port;

  mysql_start_worker (client);

  g_rec_mutex_lock (&priv->lock);
  if (!mysql_real_connect_locked (client, &local_error))
    {
      gchar *msg = local_error != NULL
	? g_strdup (local_error->message) : g_strdup ("connect failed");

      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (client, SIGNAL_CONNECTION_FAILED, 0, msg, NULL,
			      0, 0);
      g_free (msg);
      if (error != NULL && *error == NULL)
	g_propagate_error (error, local_error);
      else
	g_clear_error (&local_error);
      return client;
    }

  if (!mysql_ensure_schema_locked (client, &local_error))
    {
      gchar *msg = local_error != NULL
	? g_strdup (local_error->message) : g_strdup ("schema ensure failed");

      mysql_close_handle_locked (priv);
      mysql_set_state_locked (client, ST_MYSQL_CLIENT_STATE_FAILED);
      g_rec_mutex_unlock (&priv->lock);
      mysql_emit_signal_full (client, SIGNAL_CONNECTION_FAILED, 0, msg, NULL,
			      0, 0);
      g_free (msg);
      if (error != NULL && *error == NULL)
	g_propagate_error (error, local_error);
      else
	g_clear_error (&local_error);
      return client;
    }

  g_rec_mutex_unlock (&priv->lock);
  mysql_emit_signal_full (client, SIGNAL_CONNECTED, 0, NULL, NULL, 0, 0);
  return client;
}

STMYSQLClientState
st_mysql_client_get_state (STMYSQLClient * self)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  STMYSQLClientState state;

  g_rec_mutex_lock (&priv->lock);
  state = priv->state;
  g_rec_mutex_unlock (&priv->lock);
  return state;
}

gboolean
st_mysql_client_is_ready (STMYSQLClient * self)
{
  return st_mysql_client_get_state (self) == ST_MYSQL_CLIENT_STATE_READY;
}

void
st_mysql_client_set_notify_context (STMYSQLClient * self, GMainContext * ctx)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->notify_context != NULL)
    g_main_context_unref (priv->notify_context);
  priv->notify_context =
    ctx != NULL ? g_main_context_ref (ctx) : ref_default_notify_context ();
  g_rec_mutex_unlock (&priv->lock);
}

GMainContext *
st_mysql_client_get_notify_context (STMYSQLClient * self)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  GMainContext *ctx;

  g_rec_mutex_lock (&priv->lock);
  ctx = priv->notify_context != NULL
    ? g_main_context_ref (priv->notify_context) : NULL;
  g_rec_mutex_unlock (&priv->lock);
  return ctx;
}

void
st_mysql_client_set_max_queue_depth (STMYSQLClient * self, guint depth)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  g_mutex_lock (&priv->queue_mutex);
  priv->max_queue_depth = depth > 0 ? depth : 1;
  g_mutex_unlock (&priv->queue_mutex);
}

guint
st_mysql_client_get_queue_depth (STMYSQLClient * self)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  guint depth;

  g_mutex_lock (&priv->queue_mutex);
  depth = priv->queue_depth;
  g_mutex_unlock (&priv->queue_mutex);
  return depth;
}

gboolean
st_mysql_client_store_input_label (STMYSQLClient * self,
				   const STInput * input, GError ** error)
{
  MysqlJob *job;

  if (self == NULL || input == NULL)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
			   "invalid store_input_label args");
      return FALSE;
    }

  job = g_new0 (MysqlJob, 1);
  job->kind = JOB_LABEL;
  job->name = st_input_dup_name (input);
  job->description = g_strdup (st_input_get_description (input));
  job->label_type = g_strdup ("STInput");
  job->unit = st_input_get_unit (input);
  job->min = st_input_get_min (input);
  job->max = st_input_get_max (input);
  job->step = st_input_get_step (input);
  return mysql_enqueue (self, job, error);
}

gboolean
st_mysql_client_store_output_label (STMYSQLClient * self,
				    const STOutput * output, GError ** error)
{
  MysqlJob *job;

  if (self == NULL || output == NULL)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
			   "invalid store_output_label args");
      return FALSE;
    }

  job = g_new0 (MysqlJob, 1);
  job->kind = JOB_LABEL;
  job->name = st_output_dup_name (output);
  job->description = g_strdup (st_output_get_description (output));
  job->label_type = g_strdup ("STOutput");
  job->unit = st_output_get_unit (output);
  job->min = st_output_get_min (output);
  job->max = st_output_get_max (output);
  job->step = st_output_get_step (output);
  return mysql_enqueue (self, job, error);
}

gboolean
st_mysql_client_store_history (STMYSQLClient * self, const gchar * name,
			       gdouble value, guint64 flags, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  MysqlJob *job;

  if (name == NULL)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
			   "history name required");
      return FALSE;
    }

  job = g_new0 (MysqlJob, 1);
  job->kind = JOB_HISTORY;
  job->name = g_strdup (name);
  job->source = g_strdup (priv->source);
  job->value = value;
  job->flags = flags;
  return mysql_enqueue (self, job, error);
}

gdouble
st_mysql_client_get_last_history_value (STMYSQLClient * self,
					const char *name, GError ** error)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);
  gdouble r = ST_INVALID_VALUE;
  gchar *esc_name;
  GString *s;

  g_rec_mutex_lock (&priv->lock);
  if (!mysql_ensure_connected_locked (self, error))
    {
      g_rec_mutex_unlock (&priv->lock);
      return r;
    }

  esc_name = mysql_escape_locked (self, name);
  s = g_string_new (NULL);
  g_string_printf (s,
		   "SELECT value FROM %s.history WHERE label_id=(SELECT id FROM %s.labels WHERE name='%s') "
		   "ORDER BY timestamp DESC LIMIT 1;",
		   priv->db_name, priv->db_name, esc_name);

  if (mysql_perform_query_locked (self, s->str, "get-last-history", error))
    {
      MYSQL_RES *result = mysql_store_result (priv->handle);

      if (result != NULL)
	{
	  if (mysql_num_rows (result) == 1)
	    {
	      MYSQL_ROW row = mysql_fetch_row (result);

	      if (row != NULL && row[0] != NULL)
		sscanf (row[0], "%lf", &r);
	    }
	  mysql_free_result (result);
	}
    }

  g_rec_mutex_unlock (&priv->lock);
  g_free (esc_name);
  g_string_free (s, TRUE);
  return r;
}

gboolean
st_mysql_client_store_stats (STMYSQLClient * self, const STStats * stats,
			     GError ** error)
{
  MysqlJob *job;
  const gchar *name = NULL;

  if (stats == NULL)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
			   "stats required");
      return FALSE;
    }

  job = g_new0 (MysqlJob, 1);
  job->kind = JOB_STATS;
  st_stats_get_full (stats, &name, &job->vmsize, &job->vmrss, &job->vmswap,
		     &job->io_read, &job->io_write, &job->priority,
		     &job->threads, &job->icswitch, &job->cpu);
  job->name = g_strdup (name != NULL ? name : "");
  return mysql_enqueue (self, job, error);
}

static void
st_mysql_client_dispose (GObject * gobject)
{
  STMYSQLClient *self = ST_MYSQL_CLIENT (gobject);
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  g_mutex_lock (&priv->queue_mutex);
  priv->disposing = TRUE;
  g_mutex_unlock (&priv->queue_mutex);

  mysql_stop_worker (self);

  G_OBJECT_CLASS (st_mysql_client_parent_class)->dispose (gobject);
}

static void
st_mysql_client_finalize (GObject * gobject)
{
  STMYSQLClient *self = ST_MYSQL_CLIENT (gobject);
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  mysql_close_handle_locked (priv);
  g_rec_mutex_unlock (&priv->lock);

  g_clear_pointer (&priv->source, g_free);
  g_clear_pointer (&priv->db_name, g_free);
  g_clear_pointer (&priv->host, g_free);
  g_clear_pointer (&priv->user, g_free);
  if (priv->pass != NULL)
    {
      memset (priv->pass, 0, strlen (priv->pass));
      g_free (priv->pass);
      priv->pass = NULL;
    }
  if (priv->notify_context != NULL)
    g_main_context_unref (priv->notify_context);
  g_mutex_clear (&priv->queue_mutex);
  g_rec_mutex_clear (&priv->lock);

  G_OBJECT_CLASS (st_mysql_client_parent_class)->finalize (gobject);
}

static void
st_mysql_client_class_init (STMYSQLClientClass * klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = st_mysql_client_dispose;
  object_class->finalize = st_mysql_client_finalize;

  st_mysql_client_signals[SIGNAL_STATE_CHANGED] =
    g_signal_new ("state-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_UINT);
  st_mysql_client_signals[SIGNAL_CONNECTED] =
    g_signal_new ("connected", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
		  0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  st_mysql_client_signals[SIGNAL_DISCONNECTED] =
    g_signal_new ("disconnected", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  st_mysql_client_signals[SIGNAL_CONNECTION_FAILED] =
    g_signal_new ("connection-failed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_STRING);
  st_mysql_client_signals[SIGNAL_QUERY_FAILED] =
    g_signal_new ("query-failed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_STRING, G_TYPE_STRING);
  st_mysql_client_signals[SIGNAL_HISTORY_STORED] =
    g_signal_new ("history-stored", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
		  G_TYPE_STRING, G_TYPE_DOUBLE, G_TYPE_UINT64);
  st_mysql_client_signals[SIGNAL_STATS_STORED] =
    g_signal_new ("stats-stored", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_STRING);
  st_mysql_client_signals[SIGNAL_LABEL_STORED] =
    g_signal_new ("label-stored", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_STRING, G_TYPE_STRING);
}

static void
st_mysql_client_init (STMYSQLClient * self)
{
  STMYSQLClientPrivate *priv = ST_MYSQL_CLIENT_GET_PRIVATE (self);

  g_rec_mutex_init (&priv->lock);
  g_mutex_init (&priv->queue_mutex);
  priv->notify_context = ref_default_notify_context ();
  priv->handle = NULL;
  priv->connected = FALSE;
  priv->state = ST_MYSQL_CLIENT_STATE_IDLE;
  priv->disposing = FALSE;
  priv->max_queue_depth = ST_MYSQL_CLIENT_DEFAULT_QUEUE;
  priv->queue_depth = 0;
}
