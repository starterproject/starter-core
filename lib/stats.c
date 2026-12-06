/*
 * libstarter-core - stats.c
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
#include <errno.h>
#include <unistd.h>
#include <math.h>

#include <starter/stats.h>

#include "internals.h"

#define VMSIZE_TH 1
#define VMRSS_TH 1
#define VMSWAP_TH 1
#define IO_READ_TH 1
#define IO_WRITE_TH 1
#define PRIORITY_TH 1
#define THREADS_TH 1
#define ICSWITCH_TH 1
#define CPU_TH 1

struct _STStats
{
  GObject parent_object;
  GRecMutex lock;
  GMainContext *notify_context;
  guint notify_source;
  gboolean pending_changed;
  gchar *name;
  STStatsEntry vmsize;
  STStatsEntry vmrss;
  STStatsEntry vmswap;
  STStatsEntry io_read;
  STStatsEntry io_write;
  STStatsEntry priority;
  STStatsEntry threads;
  STStatsEntry icswitch;
  STStatsEntry cpu;
};

enum
{
  ST_STATS_SIGNAL_CHANGED,
  ST_STATS_SIGNAL_COUNT
};

static gint st_stats_signals[ST_STATS_SIGNAL_COUNT];

G_DEFINE_TYPE (STStats, st_stats, G_TYPE_OBJECT)
     static GMainContext *ref_default_notify_context (void)
{
  GMainContext *ctx = g_main_context_ref_thread_default ();

  if (ctx == NULL)
    ctx = g_main_context_ref (g_main_context_default ());
  return ctx;
}

static gboolean
on_affinity_context (STStats * self)
{
  GMainContext *td;

  if (self->notify_context == NULL)
    return TRUE;

  if (g_main_context_is_owner (self->notify_context))
    return TRUE;

  td = g_main_context_get_thread_default ();
  if (td == NULL)
    td = g_main_context_default ();

  return td == self->notify_context;
}

static void
emit_changed_unlocked (STStats * self)
{
  if (!self->pending_changed)
    return;

  self->pending_changed = FALSE;
  g_signal_emit (self, st_stats_signals[ST_STATS_SIGNAL_CHANGED], 0);
}

static gboolean
emit_changed_idle (gpointer data)
{
  STStats *self = ST_STATS (data);

  g_rec_mutex_lock (&self->lock);
  self->notify_source = 0;
  emit_changed_unlocked (self);
  g_rec_mutex_unlock (&self->lock);

  return G_SOURCE_REMOVE;
}

static void
queue_changed_locked (STStats * self)
{
  GSource *src;

  if (!self->pending_changed)
    return;

  if (on_affinity_context (self))
    {
      emit_changed_unlocked (self);
      return;
    }

  if (self->notify_source != 0)
    return;

  src = g_idle_source_new ();
  g_source_set_callback (src, emit_changed_idle, g_object_ref (self),
			 g_object_unref);
  self->notify_source = g_source_attach (src, self->notify_context);
  g_source_unref (src);
}

static gboolean
entry_diff (const STStatsEntry * oe, const STStatsEntry * ne, double th)
{
  return fabs (oe->min - ne->min) >= th
    || fabs (oe->max - ne->max) >= th || fabs (oe->last - ne->last) >= th;
}

static void
st_stats_dispose (GObject * object)
{
  STStats *self = ST_STATS (object);

  g_rec_mutex_lock (&self->lock);
  if (self->notify_source != 0 && self->notify_context != NULL)
    {
      GSource *src = g_main_context_find_source_by_id (self->notify_context,
						       self->notify_source);
      if (src != NULL)
	g_source_destroy (src);
      self->notify_source = 0;
    }
  self->pending_changed = FALSE;
  g_rec_mutex_unlock (&self->lock);

  G_OBJECT_CLASS (st_stats_parent_class)->dispose (object);
}

static void
st_stats_finalize (GObject * object)
{
  STStats *self = ST_STATS (object);

  g_free (self->name);
  if (self->notify_context != NULL)
    g_main_context_unref (self->notify_context);
  g_rec_mutex_clear (&self->lock);

  G_OBJECT_CLASS (st_stats_parent_class)->finalize (object);
}

static void
st_stats_class_init (STStatsClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->dispose = st_stats_dispose;
  gobject_class->finalize = st_stats_finalize;

  st_stats_signals[ST_STATS_SIGNAL_CHANGED] =
    g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
		  NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
st_stats_init (STStats * self)
{
  g_rec_mutex_init (&self->lock);
  self->notify_context = ref_default_notify_context ();
  self->notify_source = 0;
  self->pending_changed = FALSE;
  self->name = g_strdup ("");
  st_entry_init (&self->vmsize);
  st_entry_init (&self->vmrss);
  st_entry_init (&self->vmswap);
  st_entry_init (&self->io_read);
  st_entry_init (&self->io_write);
  st_entry_init (&self->priority);
  st_entry_init (&self->threads);
  st_entry_init (&self->icswitch);
  st_entry_init (&self->cpu);
}

STStats *
st_stats_new (const gchar * name)
{
  STStats *r;

  r = g_object_new (ST_TYPE_STATS, NULL);

  g_rec_mutex_lock (&r->lock);
  g_free (r->name);
  r->name = g_strdup (name != NULL ? name : "");
  g_rec_mutex_unlock (&r->lock);

  return r;
}

STStats *
st_stats_dup (const STStats * self)
{
  STStats *r;

  g_return_val_if_fail (ST_IS_STATS ((STStats *) self), NULL);

  r = g_object_new (ST_TYPE_STATS, NULL);

  g_rec_mutex_lock (&((STStats *) self)->lock);
  g_rec_mutex_lock (&r->lock);

  g_free (r->name);
  r->name = g_strdup (self->name != NULL ? self->name : "");

  memcpy (&r->vmsize, &self->vmsize, sizeof (STStatsEntry));
  memcpy (&r->vmrss, &self->vmrss, sizeof (STStatsEntry));
  memcpy (&r->vmswap, &self->vmswap, sizeof (STStatsEntry));
  memcpy (&r->io_read, &self->io_read, sizeof (STStatsEntry));
  memcpy (&r->io_write, &self->io_write, sizeof (STStatsEntry));
  memcpy (&r->priority, &self->priority, sizeof (STStatsEntry));
  memcpy (&r->threads, &self->threads, sizeof (STStatsEntry));
  memcpy (&r->icswitch, &self->icswitch, sizeof (STStatsEntry));
  memcpy (&r->cpu, &self->cpu, sizeof (STStatsEntry));

  g_rec_mutex_unlock (&r->lock);
  g_rec_mutex_unlock (&((STStats *) self)->lock);

  return r;
}

void
st_stats_set_notify_context (STStats * self, GMainContext * context)
{
  g_return_if_fail (ST_IS_STATS (self));

  g_rec_mutex_lock (&self->lock);
  if (self->notify_source != 0 && self->notify_context != NULL)
    {
      GSource *src = g_main_context_find_source_by_id (self->notify_context,
						       self->notify_source);
      if (src != NULL)
	g_source_destroy (src);
      self->notify_source = 0;
    }
  if (self->notify_context != NULL)
    g_main_context_unref (self->notify_context);
  self->notify_context =
    context != NULL ? g_main_context_ref (context) :
    ref_default_notify_context ();
  if (self->pending_changed)
    queue_changed_locked (self);
  g_rec_mutex_unlock (&self->lock);
}

const gchar *
st_stats_get_name (const STStats * self)
{
  return self->name;
}

gchar *
st_stats_dup_name (const STStats * self)
{
  gchar *copy;

  g_return_val_if_fail (ST_IS_STATS ((STStats *) self), NULL);

  g_rec_mutex_lock (&((STStats *) self)->lock);
  copy = g_strdup (self->name);
  g_rec_mutex_unlock (&((STStats *) self)->lock);
  return copy;
}

const STStatsEntry *
st_stats_get_vmsize (const STStats * self)
{
  return &self->vmsize;
}

const STStatsEntry *
st_stats_get_vmrss (const STStats * self)
{
  return &self->vmrss;
}

const STStatsEntry *
st_stats_get_vmswap (const STStats * self)
{
  return &self->vmswap;
}

const STStatsEntry *
st_stats_get_io_read (const STStats * self)
{
  return &self->io_read;
}

const STStatsEntry *
st_stats_get_io_write (const STStats * self)
{
  return &self->io_write;
}

const STStatsEntry *
st_stats_get_priority (const STStats * self)
{
  return &self->priority;
}

const STStatsEntry *
st_stats_get_threads (const STStats * self)
{
  return &self->threads;
}

const STStatsEntry *
st_stats_get_icswitch (const STStats * self)
{
  return &self->icswitch;
}

const STStatsEntry *
st_stats_get_cpu (const STStats * self)
{
  return &self->cpu;
}

void
st_stats_get_full (const STStats * self,
		   const gchar ** name,
		   STStatsEntry * vmsize,
		   STStatsEntry * vmrss,
		   STStatsEntry * vmswap,
		   STStatsEntry * io_read,
		   STStatsEntry * io_write,
		   STStatsEntry * priority,
		   STStatsEntry * threads,
		   STStatsEntry * icswitch, STStatsEntry * cpu)
{
  g_return_if_fail (ST_IS_STATS ((STStats *) self));

  g_rec_mutex_lock (&((STStats *) self)->lock);

  if (name)
    *name = self->name;

  if (vmsize)
    memcpy (vmsize, &self->vmsize, sizeof (STStatsEntry));

  if (vmrss)
    memcpy (vmrss, &self->vmrss, sizeof (STStatsEntry));

  if (vmswap)
    memcpy (vmswap, &self->vmswap, sizeof (STStatsEntry));

  if (io_read)
    memcpy (io_read, &self->io_read, sizeof (STStatsEntry));

  if (io_write)
    memcpy (io_write, &self->io_write, sizeof (STStatsEntry));

  if (priority)
    memcpy (priority, &self->priority, sizeof (STStatsEntry));

  if (threads)
    memcpy (threads, &self->threads, sizeof (STStatsEntry));

  if (icswitch)
    memcpy (icswitch, &self->icswitch, sizeof (STStatsEntry));

  if (cpu)
    memcpy (cpu, &self->cpu, sizeof (STStatsEntry));

  g_rec_mutex_unlock (&((STStats *) self)->lock);
}

void
st_stats_set_name (STStats * self, const gchar * v)
{
  gboolean changed;

  g_return_if_fail (ST_IS_STATS (self));

  if (v == NULL)
    v = "";

  g_rec_mutex_lock (&self->lock);
  changed = g_strcmp0 (self->name, v) != 0;
  if (changed)
    {
      g_free (self->name);
      self->name = g_strdup (v);
      self->pending_changed = TRUE;
      queue_changed_locked (self);
    }
  g_rec_mutex_unlock (&self->lock);
}

#define ST_STATS_SET_ENTRY(field, th) \
  do { \
    gboolean changed; \
    g_return_if_fail (ST_IS_STATS (self)); \
    g_return_if_fail (v != NULL); \
    g_rec_mutex_lock (&self->lock); \
    changed = entry_diff (&self->field, v, (th)); \
    memcpy (&self->field, v, sizeof (STStatsEntry)); \
    if (changed) \
      { \
	self->pending_changed = TRUE; \
	queue_changed_locked (self); \
      } \
    g_rec_mutex_unlock (&self->lock); \
  } while (0)

void
st_stats_set_vmsize (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (vmsize, VMSIZE_TH);
}

void
st_stats_set_vmrss (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (vmrss, VMRSS_TH);
}

void
st_stats_set_vmswap (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (vmswap, VMSWAP_TH);
}

void
st_stats_set_io_read (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (io_read, IO_READ_TH);
}

void
st_stats_set_io_write (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (io_write, IO_WRITE_TH);
}

void
st_stats_set_priority (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (priority, PRIORITY_TH);
}

void
st_stats_set_threads (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (threads, THREADS_TH);
}

void
st_stats_set_icswitch (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (icswitch, ICSWITCH_TH);
}

void
st_stats_set_cpu (STStats * self, const STStatsEntry * v)
{
  ST_STATS_SET_ENTRY (cpu, CPU_TH);
}

void
st_stats_set_full (STStats * self,
		   const gchar * name,
		   const STStatsEntry * vmsize,
		   const STStatsEntry * vmrss,
		   const STStatsEntry * vmswap,
		   const STStatsEntry * io_read,
		   const STStatsEntry * io_write,
		   const STStatsEntry * priority,
		   const STStatsEntry * threads,
		   const STStatsEntry * icswitch, const STStatsEntry * cpu)
{
  guint changed = 0;

  g_return_if_fail (ST_IS_STATS (self));

  g_rec_mutex_lock (&self->lock);

  if (name)
    {
      if (g_strcmp0 (self->name, name) != 0)
	changed++;

      g_free (self->name);
      self->name = g_strdup (name);
    }

  if (vmsize)
    {
      if (entry_diff (&self->vmsize, vmsize, VMSIZE_TH))
	changed++;
      memcpy (&self->vmsize, vmsize, sizeof (STStatsEntry));
    }

  if (vmrss)
    {
      if (entry_diff (&self->vmrss, vmrss, VMRSS_TH))
	changed++;
      memcpy (&self->vmrss, vmrss, sizeof (STStatsEntry));
    }

  if (vmswap)
    {
      if (entry_diff (&self->vmswap, vmswap, VMSWAP_TH))
	changed++;
      memcpy (&self->vmswap, vmswap, sizeof (STStatsEntry));
    }

  if (io_read)
    {
      if (entry_diff (&self->io_read, io_read, IO_READ_TH))
	changed++;
      memcpy (&self->io_read, io_read, sizeof (STStatsEntry));
    }

  if (io_write)
    {
      if (entry_diff (&self->io_write, io_write, IO_WRITE_TH))
	changed++;
      memcpy (&self->io_write, io_write, sizeof (STStatsEntry));
    }

  if (priority)
    {
      if (entry_diff (&self->priority, priority, PRIORITY_TH))
	changed++;
      memcpy (&self->priority, priority, sizeof (STStatsEntry));
    }

  if (threads)
    {
      if (entry_diff (&self->threads, threads, THREADS_TH))
	changed++;
      memcpy (&self->threads, threads, sizeof (STStatsEntry));
    }

  if (icswitch)
    {
      if (entry_diff (&self->icswitch, icswitch, ICSWITCH_TH))
	changed++;
      memcpy (&self->icswitch, icswitch, sizeof (STStatsEntry));
    }

  if (cpu)
    {
      if (entry_diff (&self->cpu, cpu, CPU_TH))
	changed++;
      memcpy (&self->cpu, cpu, sizeof (STStatsEntry));
    }

  if (changed)
    {
      self->pending_changed = TRUE;
      queue_changed_locked (self);
    }

  g_rec_mutex_unlock (&self->lock);
}

void
st_entry_init (STStatsEntry * entry)
{
  entry->min = G_MAXDOUBLE;
  entry->max = G_MINDOUBLE;
  entry->last = 0;
}

void
st_entry_update (STStatsEntry * entry, double val)
{
  if (val < entry->min)
    entry->min = val;

  if (val > entry->max)
    entry->max = val;

  entry->last = val;
}
