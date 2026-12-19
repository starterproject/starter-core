/*
 * libstarter-core - mysql-client.h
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

#ifndef STARTER_MYSQL_CLIENT_H_INCLUDED
#define STARTER_MYSQL_CLIENT_H_INCLUDED

#include <glib-object.h>

#include <starter/stats.h>
#include <starter/input.h>
#include <starter/output.h>

G_BEGIN_DECLS
#define ST_TYPE_MYSQL_CLIENT (st_mysql_client_get_type ())
G_DECLARE_DERIVABLE_TYPE (STMYSQLClient, st_mysql_client, ST, MYSQL_CLIENT,
			  GObject)
     typedef enum
     {
       ST_MYSQL_CLIENT_STATE_IDLE = 0,
       ST_MYSQL_CLIENT_STATE_CONNECTING,
       ST_MYSQL_CLIENT_STATE_READY,
       ST_MYSQL_CLIENT_STATE_FAILED
     } STMYSQLClientState;

     struct _STMYSQLClientClass
     {
       GObjectClass parent_class;

       gpointer padding[0x08];
     };

/*
 * GObject signals (emitted on the client notify_context):
 *   state-changed (guint state)
 *   connected ()
 *   disconnected ()
 *   connection-failed (gchar *message)
 *   query-failed (gchar *op, gchar *message)
 *   history-stored (gchar *name, gdouble value, guint64 flags)
 *   stats-stored (gchar *service_name)
 *   label-stored (gchar *name, gchar *type)  — type is "STInput" or "STOutput"
 *
 * Borrowed strings are valid only during the handler.
 * store_* enqueue writes and return TRUE if queued; success/fail arrive via
 * history-stored / stats-stored / label-stored / query-failed.
 */

/* @db_name is required (non-NULL, non-empty, valid identifier). Invalid → NULL.
 * Connects without selecting a schema, then runs st_mysql_client_ensure_schema.
 * On connect or schema failure the object is returned in FAILED state with
 * @error set (caller may discard it and run without MySQL). */
     STMYSQLClient *st_mysql_client_new (const gchar * source,
					 const gchar * host, guint16 port,
					 const char *user, const gchar * pass,
					 const gchar * db_name,
					 GError ** error);

     gboolean st_mysql_client_validate_db_name (const gchar * name,
						GError ** error);

/* Idempotent CREATE DATABASE / CREATE TABLE IF NOT EXISTS (labels, history,
 * stats, health_checks). Requires an established server connection. */
     gboolean st_mysql_client_ensure_schema (STMYSQLClient * self,
					     GError ** error);

     STMYSQLClientState st_mysql_client_get_state (STMYSQLClient * self);
     gboolean st_mysql_client_is_ready (STMYSQLClient * self);

     void st_mysql_client_set_notify_context (STMYSQLClient * self,
					      GMainContext * ctx);
     GMainContext *st_mysql_client_get_notify_context (STMYSQLClient * self);

/* Test/ops: bound the async write queue (default 1024). */
     void st_mysql_client_set_max_queue_depth (STMYSQLClient * self,
					       guint depth);
     guint st_mysql_client_get_queue_depth (STMYSQLClient * self);

     gboolean st_mysql_client_store_input_label (STMYSQLClient * self,
						 const STInput * input,
						 GError ** error);
     gboolean st_mysql_client_store_output_label (STMYSQLClient * self,
						  const STOutput * output,
						  GError ** error);
     gboolean st_mysql_client_store_history (STMYSQLClient * self,
					     const gchar * name,
					     gdouble value, guint64 flags,
					     GError ** error);
     gdouble st_mysql_client_get_last_history_value (STMYSQLClient * self,
						     const char *name,
						     GError ** error);
     gboolean st_mysql_client_store_stats (STMYSQLClient * self,
					   const STStats * stats,
					   GError ** error);

G_END_DECLS
#endif /* STARTER_MYSQL_CLIENT_H_INCLUDED */
