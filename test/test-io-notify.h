/*
 * starter-core - test-io-notify.h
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
 * Shared helpers for STInput / STOutput notify + affinity unit tests.
 */

#ifndef TEST_IO_NOTIFY_H_INCLUDED
#define TEST_IO_NOTIFY_H_INCLUDED

#include <string.h>
#include <glib.h>
#include <gio/gio.h>

typedef struct
{
  guint notify_count;
  guint name_notify_count;
  guint description_notify_count;
  guint unit_notify_count;
  guint min_notify_count;
  guint max_notify_count;
  guint step_notify_count;
  guint val_notify_count;
  guint flags_notify_count;
  GThread *val_notify_thread;
  GList *pspec_order;		/* owned gchar* names, newest prepended */
} IoNotifyTracker;

static inline void
io_notify_tracker_reset (IoNotifyTracker * t)
{
  g_list_free_full (t->pspec_order, g_free);
  memset (t, 0, sizeof (*t));
}

static inline void
io_notify_tracker_clear (IoNotifyTracker * t)
{
  g_list_free_full (t->pspec_order, g_free);
  t->pspec_order = NULL;
}

static inline void
io_notify_tracker_on_notify (GObject * obj, GParamSpec * pspec,
			     gpointer user_data)
{
  IoNotifyTracker *t = user_data;

  (void) obj;
  t->notify_count++;
  if (pspec == NULL || pspec->name == NULL)
    return;

  t->pspec_order = g_list_prepend (t->pspec_order, g_strdup (pspec->name));

  if (g_strcmp0 (pspec->name, "name") == 0)
    t->name_notify_count++;
  else if (g_strcmp0 (pspec->name, "description") == 0)
    t->description_notify_count++;
  else if (g_strcmp0 (pspec->name, "unit") == 0)
    t->unit_notify_count++;
  else if (g_strcmp0 (pspec->name, "min") == 0)
    t->min_notify_count++;
  else if (g_strcmp0 (pspec->name, "max") == 0)
    t->max_notify_count++;
  else if (g_strcmp0 (pspec->name, "step") == 0)
    t->step_notify_count++;
  else if (g_strcmp0 (pspec->name, "val") == 0)
    {
      t->val_notify_count++;
      t->val_notify_thread = g_thread_self ();
    }
  else if (g_strcmp0 (pspec->name, "flags") == 0)
    t->flags_notify_count++;
}

typedef struct
{
  GObject *object;
  GMainContext *affinity;
  GMainLoop *loop;
  GThread *handler_thread;
  guint notifies;
  gdouble set_val;
    gboolean (*set_val_fn) (GObject * obj, gdouble val, GError ** error);
} IoAffinityJob;

static inline void
io_affinity_on_notify (GObject * obj, GParamSpec * pspec, gpointer user_data)
{
  IoAffinityJob *job = user_data;

  (void) obj;
  (void) pspec;
  job->notifies++;
  job->handler_thread = g_thread_self ();
  g_main_loop_quit (job->loop);
}

static inline gpointer
io_affinity_writer_fn (gpointer data)
{
  IoAffinityJob *job = data;
  GError *error = NULL;

  g_usleep (20000);
  g_assert_true (job->set_val_fn (job->object, job->set_val, &error));
  g_assert_no_error (error);
  return NULL;
}

#endif /* TEST_IO_NOTIFY_H_INCLUDED */
