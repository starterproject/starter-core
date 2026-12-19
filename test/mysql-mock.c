/*
 * starter-core - mysql-mock.c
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
 *
 * libmysqlmock — LD_PRELOAD shim for test-mysql-client.
 * Intercepts a subset of the MySQL C API so unit tests can run without a
 * live server. Control hooks are dlsym'd by test-mysql-client.c.
 */

#define _GNU_SOURCE

#include <glib.h>
#include <mysql/mysql.h>
#include <pthread.h>
#include <string.h>
#include <stdlib.h>

typedef struct
{
  int connected;
  char last_error[256];
} MockMysql;

static pthread_mutex_t mock_lock = PTHREAD_MUTEX_INITIALIZER;
static gboolean fail_connect = FALSE;
static gboolean fail_query = FALSE;
static gboolean fail_ping_once = FALSE;
static gboolean fail_ping_always = FALSE;
static gboolean block_query = FALSE;
static guint connect_count = 0;
static gchar *last_query = NULL;
static gchar *row_value = NULL;
static GPtrArray *all_queries = NULL;

static void
mock_set_error (MockMysql * m, const char *msg)
{
  if (m == NULL)
    return;
  g_strlcpy (m->last_error, msg != NULL ? msg : "mock error",
	     sizeof (m->last_error));
}

void
mock_mysql_set_query_failure (gboolean v)
{
  pthread_mutex_lock (&mock_lock);
  fail_query = v;
  pthread_mutex_unlock (&mock_lock);
}

void
mock_mysql_set_row_value (const gchar * v)
{
  pthread_mutex_lock (&mock_lock);
  g_free (row_value);
  row_value = g_strdup (v);
  pthread_mutex_unlock (&mock_lock);
}

const gchar *
mock_mysql_get_last_query (void)
{
  const gchar *r;

  pthread_mutex_lock (&mock_lock);
  r = last_query;
  pthread_mutex_unlock (&mock_lock);
  return r;
}

gboolean
mock_mysql_saw_query_substr (const gchar * substr)
{
  guint i;
  gboolean found = FALSE;

  if (substr == NULL)
    return FALSE;

  pthread_mutex_lock (&mock_lock);
  if (all_queries != NULL)
    {
      for (i = 0; i < all_queries->len; i++)
	{
	  const gchar *q = g_ptr_array_index (all_queries, i);

	  if (q != NULL && strstr (q, substr) != NULL)
	    {
	      found = TRUE;
	      break;
	    }
	}
    }
  pthread_mutex_unlock (&mock_lock);
  return found;
}

void
mock_mysql_set_connect_failure (gboolean v)
{
  pthread_mutex_lock (&mock_lock);
  fail_connect = v;
  pthread_mutex_unlock (&mock_lock);
}

void
mock_mysql_set_fail_ping_once (gboolean v)
{
  pthread_mutex_lock (&mock_lock);
  fail_ping_once = v;
  pthread_mutex_unlock (&mock_lock);
}

void
mock_mysql_set_fail_ping_always (gboolean v)
{
  pthread_mutex_lock (&mock_lock);
  fail_ping_always = v;
  pthread_mutex_unlock (&mock_lock);
}

void
mock_mysql_set_block_query (gboolean v)
{
  pthread_mutex_lock (&mock_lock);
  block_query = v;
  pthread_mutex_unlock (&mock_lock);
}

guint
mock_mysql_get_connect_count (void)
{
  guint n;

  pthread_mutex_lock (&mock_lock);
  n = connect_count;
  pthread_mutex_unlock (&mock_lock);
  return n;
}

void
mock_mysql_reset_counters (void)
{
  pthread_mutex_lock (&mock_lock);
  fail_connect = FALSE;
  fail_query = FALSE;
  fail_ping_once = FALSE;
  fail_ping_always = FALSE;
  block_query = FALSE;
  connect_count = 0;
  g_clear_pointer (&last_query, g_free);
  g_clear_pointer (&row_value, g_free);
  if (all_queries != NULL)
    g_ptr_array_set_size (all_queries, 0);
  else
    all_queries = g_ptr_array_new_with_free_func (g_free);
  pthread_mutex_unlock (&mock_lock);
}

MYSQL *
mysql_init (MYSQL * mysql)
{
  MockMysql *m;

  (void) mysql;
  m = g_new0 (MockMysql, 1);
  m->last_error[0] = '\0';
  return (MYSQL *) m;
}

void
mysql_close (MYSQL * mysql)
{
  g_free (mysql);
}

int
mysql_options (MYSQL * mysql, enum mysql_option option, const void *arg)
{
  (void) mysql;
  (void) option;
  (void) arg;
  return 0;
}

MYSQL *
mysql_real_connect (MYSQL * mysql, const char *host, const char *user,
		    const char *passwd, const char *db, unsigned int port,
		    const char *unix_socket, unsigned long clientflag)
{
  MockMysql *m = (MockMysql *) mysql;

  (void) host;
  (void) user;
  (void) passwd;
  (void) db;
  (void) port;
  (void) unix_socket;
  (void) clientflag;

  pthread_mutex_lock (&mock_lock);
  connect_count++;
  if (fail_connect)
    {
      mock_set_error (m, "mock connect failure");
      pthread_mutex_unlock (&mock_lock);
      return NULL;
    }
  if (m != NULL)
    m->connected = 1;
  pthread_mutex_unlock (&mock_lock);
  return mysql;
}

int
mysql_select_db (MYSQL * mysql, const char *db)
{
  MockMysql *m = (MockMysql *) mysql;

  (void) db;
  if (m == NULL || !m->connected)
    {
      if (m != NULL)
	mock_set_error (m, "not connected");
      return 1;
    }
  return 0;
}

int
mysql_ping (MYSQL * mysql)
{
  MockMysql *m = (MockMysql *) mysql;

  pthread_mutex_lock (&mock_lock);
  if (fail_ping_always || fail_ping_once)
    {
      fail_ping_once = FALSE;
      if (m != NULL)
	{
	  m->connected = 0;
	  mock_set_error (m, "mock ping failure");
	}
      pthread_mutex_unlock (&mock_lock);
      return 1;
    }
  pthread_mutex_unlock (&mock_lock);
  return (m != NULL && m->connected) ? 0 : 1;
}

const char *
mysql_error (MYSQL * mysql)
{
  MockMysql *m = (MockMysql *) mysql;

  if (m == NULL || m->last_error[0] == '\0')
    return "";
  return m->last_error;
}

unsigned long
mysql_real_escape_string (MYSQL * mysql, char *to, const char *from,
			  unsigned long length)
{
  unsigned long i;
  unsigned long o = 0;

  (void) mysql;
  if (from == NULL || to == NULL)
    return 0;

  for (i = 0; i < length; i++)
    {
      char c = from[i];

      if (c == '\'' || c == '\\' || c == '"')
	to[o++] = '\\';
      to[o++] = c;
    }
  to[o] = '\0';
  return o;
}

int
mysql_query (MYSQL * mysql, const char *q)
{
  MockMysql *m = (MockMysql *) mysql;

  pthread_mutex_lock (&mock_lock);
  while (block_query)
    {
      pthread_mutex_unlock (&mock_lock);
      g_usleep (10000);
      pthread_mutex_lock (&mock_lock);
    }

  g_free (last_query);
  last_query = g_strdup (q != NULL ? q : "");
  if (all_queries == NULL)
    all_queries = g_ptr_array_new_with_free_func (g_free);
  g_ptr_array_add (all_queries, g_strdup (last_query));

  if (fail_query)
    {
      mock_set_error (m, "mock query failure");
      pthread_mutex_unlock (&mock_lock);
      return 1;
    }

  if (m != NULL)
    m->last_error[0] = '\0';
  pthread_mutex_unlock (&mock_lock);
  return 0;
}

typedef struct
{
  char **row;
  int fetched;
} MockResult;

MYSQL_RES *
mysql_store_result (MYSQL * mysql)
{
  MockResult *res;
  MockMysql *m = (MockMysql *) mysql;

  (void) m;
  res = g_new0 (MockResult, 1);
  res->row = g_new0 (char *, 2);
  pthread_mutex_lock (&mock_lock);
  res->row[0] = g_strdup (row_value != NULL ? row_value : "0");
  pthread_mutex_unlock (&mock_lock);
  res->row[1] = NULL;
  return (MYSQL_RES *) res;
}

MYSQL_ROW
mysql_fetch_row (MYSQL_RES * result)
{
  MockResult *res = (MockResult *) result;

  if (res == NULL || res->fetched)
    return NULL;
  res->fetched = 1;
  return res->row;
}

void
mysql_free_result (MYSQL_RES * result)
{
  MockResult *res = (MockResult *) result;

  if (res == NULL)
    return;
  if (res->row != NULL)
    {
      g_free (res->row[0]);
      g_free (res->row);
    }
  g_free (res);
}

unsigned int
mysql_num_fields (MYSQL_RES * result)
{
  (void) result;
  return 1;
}

my_ulonglong
mysql_num_rows (MYSQL_RES * result)
{
  (void) result;
  return 1;
}

unsigned int
mysql_errno (MYSQL * mysql)
{
  MockMysql *m = (MockMysql *) mysql;

  if (m != NULL && m->last_error[0] != '\0')
    return 1;
  return 0;
}
