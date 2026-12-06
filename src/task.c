/*
 * starter-core - task.c
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "task.h"

#include <string.h>

struct _STCoreTask
{
  GObject parent_instance;

  guint64 id;
  STCoreTaskState state;
  guint timeout_ms;
  gint64 deadline_us;

  GArray *deps;			/* guint64 */
  GPtrArray *resources;		/* gchar* */

  STCoreTaskExecuteFunc execute;
  gpointer user_data;
  GDestroyNotify destroy_user_data;

  GCancellable *cancellable;
};

enum
{
  PROP_0,
  PROP_ID,
  PROP_STATE,
  PROP_TIMEOUT_MS,
  N_PROPS
};

static GParamSpec *props[N_PROPS];

G_DEFINE_TYPE (STCoreTask, st_core_task, G_TYPE_OBJECT)
     static void st_core_task_dispose (GObject * object)
{
  STCoreTask *self = ST_CORE_TASK (object);

  if (self->cancellable)
    {
      g_cancellable_cancel (self->cancellable);
      g_clear_object (&self->cancellable);
    }

  if (self->destroy_user_data && self->user_data)
    {
      self->destroy_user_data (self->user_data);
      self->user_data = NULL;
      self->destroy_user_data = NULL;
    }

  G_OBJECT_CLASS (st_core_task_parent_class)->dispose (object);
}

static void
st_core_task_finalize (GObject * object)
{
  STCoreTask *self = ST_CORE_TASK (object);

  if (self->deps)
    g_array_unref (self->deps);
  if (self->resources)
    g_ptr_array_unref (self->resources);

  G_OBJECT_CLASS (st_core_task_parent_class)->finalize (object);
}

static void
st_core_task_get_property (GObject * object, guint prop_id, GValue * value,
			   GParamSpec * pspec)
{
  STCoreTask *self = ST_CORE_TASK (object);

  switch (prop_id)
    {
    case PROP_ID:
      g_value_set_uint64 (value, self->id);
      break;
    case PROP_STATE:
      g_value_set_uint (value, (guint) self->state);
      break;
    case PROP_TIMEOUT_MS:
      g_value_set_uint (value, self->timeout_ms);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
st_core_task_class_init (STCoreTaskClass * klass)
{
  GObjectClass *oclass = G_OBJECT_CLASS (klass);

  oclass->dispose = st_core_task_dispose;
  oclass->finalize = st_core_task_finalize;
  oclass->get_property = st_core_task_get_property;

  props[PROP_ID] =
    g_param_spec_uint64 ("id", "Id", "Monotonic task id", 0, G_MAXUINT64, 0,
			 G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  props[PROP_STATE] =
    g_param_spec_uint ("state", "State", "Task state", 0,
		       ST_CORE_TASK_STATE_TIMED_OUT,
		       ST_CORE_TASK_STATE_PENDING,
		       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  props[PROP_TIMEOUT_MS] =
    g_param_spec_uint ("timeout-ms", "Timeout", "Lifetime lifetime timeout",
		       1, G_MAXUINT, 5000,
		       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (oclass, N_PROPS, props);
}

static void
st_core_task_init (STCoreTask * self)
{
  self->state = ST_CORE_TASK_STATE_PENDING;
  self->deps = g_array_new (FALSE, FALSE, sizeof (guint64));
  self->resources = g_ptr_array_new_with_free_func (g_free);
  self->cancellable = g_cancellable_new ();
}

STCoreTask *
st_core_task_new (guint timeout_ms, STCoreTaskExecuteFunc execute,
		  gpointer user_data, GDestroyNotify destroy_user_data,
		  GError ** error)
{
  STCoreTask *self;

  if (timeout_ms == 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			   "task timeout_ms must be > 0");
      return NULL;
    }
  if (execute == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			   "task execute callback is required");
      return NULL;
    }

  self = g_object_new (ST_CORE_TYPE_TASK, NULL);
  self->timeout_ms = timeout_ms;
  self->execute = execute;
  self->user_data = user_data;
  self->destroy_user_data = destroy_user_data;
  return self;
}

guint64
st_core_task_get_id (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), 0);
  return self->id;
}

STCoreTaskState
st_core_task_get_state (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), ST_CORE_TASK_STATE_FAILED);
  return self->state;
}

guint
st_core_task_get_timeout_ms (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), 0);
  return self->timeout_ms;
}

GCancellable *
st_core_task_get_cancellable (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), NULL);
  return self->cancellable;
}

void
st_core_task_add_dependency (STCoreTask * self, guint64 dep_id)
{
  g_return_if_fail (ST_CORE_IS_TASK (self));
  g_array_append_val (self->deps, dep_id);
}

guint
st_core_task_get_n_dependencies (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), 0);
  return self->deps->len;
}

guint64
st_core_task_get_dependency (STCoreTask * self, guint index)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), 0);
  g_return_val_if_fail (index < self->deps->len, 0);
  return g_array_index (self->deps, guint64, index);
}

void
st_core_task_add_resource (STCoreTask * self, const gchar * name)
{
  g_return_if_fail (ST_CORE_IS_TASK (self));
  g_return_if_fail (name != NULL && name[0] != '\0');
  g_ptr_array_add (self->resources, g_strdup (name));
}

guint
st_core_task_get_n_resources (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), 0);
  return self->resources->len;
}

const gchar *
st_core_task_get_resource (STCoreTask * self, guint index)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), NULL);
  g_return_val_if_fail (index < self->resources->len, NULL);
  return self->resources->pdata[index];
}

void
st_core_task_set_id (STCoreTask * self, guint64 id)
{
  g_return_if_fail (ST_CORE_IS_TASK (self));
  self->id = id;
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_ID]);
}

void
st_core_task_set_state (STCoreTask * self, STCoreTaskState state)
{
  g_return_if_fail (ST_CORE_IS_TASK (self));
  if (self->state == state)
    return;
  self->state = state;
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_STATE]);
}

void
st_core_task_set_deadline (STCoreTask * self, gint64 deadline_us)
{
  g_return_if_fail (ST_CORE_IS_TASK (self));
  self->deadline_us = deadline_us;
}

gint64
st_core_task_get_deadline (STCoreTask * self)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), 0);
  return self->deadline_us;
}

gboolean
st_core_task_run_execute (STCoreTask * self, GError ** error)
{
  g_return_val_if_fail (ST_CORE_IS_TASK (self), FALSE);
  g_return_val_if_fail (self->execute != NULL, FALSE);

  if (g_cancellable_set_error_if_cancelled (self->cancellable, error))
    return FALSE;

  return self->execute (self, self->user_data, self->cancellable, error);
}
