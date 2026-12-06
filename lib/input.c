/*
 * libstarter-core - input.c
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

#include <math.h>
#include <float.h>
#include <string.h>

#include <glib.h>

#include <starter/error.h>
#include <starter/input.h>

#include "internals.h"

enum
{
  PROP_0,
  PROP_NAME,
  PROP_DESCRIPTION,
  PROP_UNIT,
  PROP_MIN,
  PROP_MAX,
  PROP_STEP,
  PROP_VAL,
  PROP_FLAGS,
  N_PROPERTIES
};

enum
{
  PENDING_NAME = 1 << 0,
  PENDING_DESCRIPTION = 1 << 1,
  PENDING_UNIT = 1 << 2,
  PENDING_MIN = 1 << 3,
  PENDING_MAX = 1 << 4,
  PENDING_STEP = 1 << 5,
  PENDING_VAL = 1 << 6,
  PENDING_FLAGS = 1 << 7
};

typedef struct
{
  GRecMutex lock;
  GMainContext *notify_context;
  guint notify_source;
  guint pending;

  gchar *name;
  gchar *descr;
  STUnit unit;
  gdouble val;
  gdouble min;
  gdouble max;
  gdouble step;
  guint64 flags;
} STInputPrivate;

static GParamSpec *st_input_properties[N_PROPERTIES] = { NULL, };

G_DEFINE_TYPE_WITH_PRIVATE (STInput, st_input, G_TYPE_OBJECT)
#define ST_INPUT_GET_PRIVATE(obj) \
    ((STInputPrivate *) st_input_get_instance_private (ST_INPUT (obj)))
     static gdouble round_to_step (gdouble value, gdouble step)
{
  if (ABS (step) <= DBL_MIN)
    return value;

  return round (value / step) * step;
}

static gboolean
nearly_equal (gdouble a, gdouble b, gdouble step)
{
  gdouble tol = DBL_EPSILON * (1.0 + ABS (a) + ABS (b)) * 8.0;

  if (ABS (step) > DBL_MIN)
    tol = MAX (tol, ABS (step) * 1e-9);

  return ABS (a - b) <= tol;
}

static gdouble
snap_to_step (gdouble requested, gdouble step, const gchar * what,
	      const gchar * name)
{
  gdouble snapped = round_to_step (requested, step);

  if (!nearly_equal (requested, snapped, step))
    LOGW ("%s %s: requested %.17g, set %.17g to match step %.17g",
	  what, name ? name : "?", requested, snapped, step);

  return snapped;
}

static GMainContext *
ref_default_notify_context (void)
{
  GMainContext *ctx = g_main_context_ref_thread_default ();

  if (ctx == NULL)
    ctx = g_main_context_ref (g_main_context_default ());

  return ctx;
}

static gboolean
on_affinity_context (STInputPrivate * priv)
{
  GMainContext *td;

  if (priv->notify_context == NULL)
    return TRUE;

  if (g_main_context_is_owner (priv->notify_context))
    return TRUE;

  td = g_main_context_get_thread_default ();
  if (td == NULL)
    td = g_main_context_default ();

  return td == priv->notify_context;
}

static void
emit_pending_unlocked (STInput * self)
{
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (self);
  guint pending = priv->pending;

  priv->pending = 0;
  if (pending == 0)
    return;

  g_object_freeze_notify (G_OBJECT (self));

  if (pending & PENDING_NAME)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_input_properties[PROP_NAME]);
  if (pending & PENDING_DESCRIPTION)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_input_properties[PROP_DESCRIPTION]);
  if (pending & PENDING_UNIT)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_input_properties[PROP_UNIT]);
  if (pending & PENDING_MIN)
    g_object_notify_by_pspec (G_OBJECT (self), st_input_properties[PROP_MIN]);
  if (pending & PENDING_MAX)
    g_object_notify_by_pspec (G_OBJECT (self), st_input_properties[PROP_MAX]);
  if (pending & PENDING_STEP)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_input_properties[PROP_STEP]);
  if (pending & PENDING_VAL)
    g_object_notify_by_pspec (G_OBJECT (self), st_input_properties[PROP_VAL]);
  if (pending & PENDING_FLAGS)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_input_properties[PROP_FLAGS]);

  g_object_thaw_notify (G_OBJECT (self));
}

static gboolean
emit_pending_idle (gpointer data)
{
  STInput *self = ST_INPUT (data);
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  priv->notify_source = 0;
  emit_pending_unlocked (self);
  g_rec_mutex_unlock (&priv->lock);

  return G_SOURCE_REMOVE;
}

static void
queue_notify_locked (STInput * self)
{
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (self);
  GSource *src;

  if (priv->pending == 0)
    return;

  if (on_affinity_context (priv))
    {
      emit_pending_unlocked (self);
      return;
    }

  if (priv->notify_source != 0)
    return;

  src = g_idle_source_new ();
  g_source_set_callback (src, emit_pending_idle, g_object_ref (self),
			 g_object_unref);
  priv->notify_source = g_source_attach (src, priv->notify_context);
  g_source_unref (src);
}

static void
st_input_set_property (GObject * object, guint prop_id,
		       const GValue * value, GParamSpec * pspec)
{
  STInput *self = ST_INPUT (object);
  GError *error = NULL;

  switch (prop_id)
    {
    case PROP_NAME:
      if (!st_input_set_name (self, g_value_get_string (value), &error))
	{
	  LOGE ("set property name: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_DESCRIPTION:
      if (!st_input_set_description
	  (self, g_value_get_string (value), &error))
	{
	  LOGE ("set property description: %s",
		error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_UNIT:
      if (!st_input_set_unit (self, (STUnit) g_value_get_int (value), &error))
	{
	  LOGE ("set property unit: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_MIN:
      if (!st_input_set_min (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property min: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_MAX:
      if (!st_input_set_max (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property max: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_STEP:
      if (!st_input_set_step (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property step: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_VAL:
      if (!st_input_set_val (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property val: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_FLAGS:
      if (!st_input_set_flags (self, g_value_get_uint64 (value), &error))
	{
	  LOGE ("set property flags: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
st_input_get_property (GObject * object, guint prop_id, GValue * value,
		       GParamSpec * pspec)
{
  STInput *self = ST_INPUT (object);
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);

  switch (prop_id)
    {
    case PROP_NAME:
      g_value_set_string (value, priv->name);
      break;
    case PROP_DESCRIPTION:
      g_value_set_string (value, priv->descr);
      break;
    case PROP_UNIT:
      g_value_set_int (value, (gint) priv->unit);
      break;
    case PROP_MIN:
      g_value_set_double (value, priv->min);
      break;
    case PROP_MAX:
      g_value_set_double (value, priv->max);
      break;
    case PROP_STEP:
      g_value_set_double (value, priv->step);
      break;
    case PROP_VAL:
      g_value_set_double (value, priv->val);
      break;
    case PROP_FLAGS:
      g_value_set_uint64 (value, priv->flags);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }

  g_rec_mutex_unlock (&priv->lock);
}

static void
st_input_dispose (GObject * object)
{
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (object);

  g_rec_mutex_lock (&priv->lock);
  if (priv->notify_source != 0 && priv->notify_context != NULL)
    {
      GSource *src = g_main_context_find_source_by_id (priv->notify_context,
						       priv->notify_source);
      if (src != NULL)
	g_source_destroy (src);
      priv->notify_source = 0;
    }
  priv->pending = 0;
  g_rec_mutex_unlock (&priv->lock);

  G_OBJECT_CLASS (st_input_parent_class)->dispose (object);
}

static void
st_input_finalize (GObject * object)
{
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (object);

  LOGD ("finalize STInput %p", object);

  g_free (priv->name);
  g_free (priv->descr);
  if (priv->notify_context)
    g_main_context_unref (priv->notify_context);
  g_rec_mutex_clear (&priv->lock);

  G_OBJECT_CLASS (st_input_parent_class)->finalize (object);
}

static void
st_input_class_init (STInputClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->set_property = st_input_set_property;
  gobject_class->get_property = st_input_get_property;
  gobject_class->dispose = st_input_dispose;
  gobject_class->finalize = st_input_finalize;

  st_input_properties[PROP_NAME] =
    g_param_spec_string ("name", "Name", "Input name",
			 NULL, G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_DESCRIPTION] =
    g_param_spec_string ("description", "Description", "Input description",
			 NULL, G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_UNIT] =
    g_param_spec_int ("unit", "Unit", "Engineering unit",
		      ST_UNIT_NULL, ST_UNIT_N_UNITS - 1, ST_UNIT_NULL,
		      G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
		      G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_MIN] =
    g_param_spec_double ("min", "Min", "Minimum value",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 0.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_MAX] =
    g_param_spec_double ("max", "Max", "Maximum value",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 0.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_STEP] =
    g_param_spec_double ("step", "Step", "Value step",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 1.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_VAL] =
    g_param_spec_double ("val", "Val", "Current value",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 0.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_input_properties[PROP_FLAGS] =
    g_param_spec_uint64 ("flags", "Flags", "I/O flags",
			 0, G_MAXUINT64, 0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (gobject_class, N_PROPERTIES,
				     st_input_properties);
}

static void
st_input_init (STInput * self)
{
  STInputPrivate *priv = ST_INPUT_GET_PRIVATE (self);

  g_rec_mutex_init (&priv->lock);
  priv->notify_context = ref_default_notify_context ();
  priv->notify_source = 0;
  priv->pending = 0;
}

STInput *
st_input_new (const gchar * name, const gchar * description, STUnit unit,
	      gdouble min, gdouble max, gdouble step, gdouble val,
	      guint64 flags, GError ** error)
{
  STInput *r;
  STInputPrivate *priv;

  if (name == NULL || *name == '\0')
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "input name is required");
      LOGE ("st_input_new: name is required");
      return NULL;
    }

  if (ABS (step) <= DBL_MIN)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "input step must be non-zero");
      LOGE ("st_input_new: step must be non-zero (name=%s)", name);
      return NULL;
    }

  min = snap_to_step (min, step, "input min", name);
  max = snap_to_step (max, step, "input max", name);
  val = snap_to_step (val, step, "input val", name);

  if (!(min <= val && val <= max))
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "input min/max/val not compatible after step snap");
      LOGE ("st_input_new: range invalid for %s (min=%g max=%g val=%g)",
	    name, min, max, val);
      return NULL;
    }

  r = g_object_new (ST_TYPE_INPUT, NULL);
  priv = ST_INPUT_GET_PRIVATE (r);

  g_rec_mutex_lock (&priv->lock);
  priv->name = g_strdup (name);
  priv->descr = g_strdup (description);
  priv->unit = unit;
  priv->min = min;
  priv->max = max;
  priv->step = step;
  priv->val = val;
  priv->flags = flags;
  g_rec_mutex_unlock (&priv->lock);

  return r;
}

STInput *
st_input_dup (const STInput * self)
{
  STInput *r;
  STInputPrivate *priv;
  STInputPrivate *xpriv;
  gchar *name;
  gchar *descr;
  STUnit unit;
  gdouble min, max, step, val;
  guint64 flags;
  GMainContext *ctx;
  GError *error = NULL;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), NULL);

  xpriv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&xpriv->lock);
  name = g_strdup (xpriv->name);
  descr = g_strdup (xpriv->descr);
  unit = xpriv->unit;
  min = xpriv->min;
  max = xpriv->max;
  step = xpriv->step;
  val = xpriv->val;
  flags = xpriv->flags;
  ctx =
    xpriv->notify_context ? g_main_context_ref (xpriv->notify_context) : NULL;
  g_rec_mutex_unlock (&xpriv->lock);

  r = st_input_new (name, descr, unit, min, max, step, val, flags, &error);
  g_free (name);
  g_free (descr);
  if (r == NULL)
    {
      LOGE ("st_input_dup failed: %s", error ? error->message : "?");
      g_clear_error (&error);
      if (ctx)
	g_main_context_unref (ctx);
      return NULL;
    }

  if (ctx)
    {
      st_input_set_notify_context (r, ctx);
      g_main_context_unref (ctx);
    }

  return r;
}

void
st_input_set_notify_context (STInput * self, GMainContext * context)
{
  STInputPrivate *priv;

  g_return_if_fail (ST_IS_INPUT (self));
  priv = ST_INPUT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->notify_source != 0 && priv->notify_context != NULL)
    {
      GSource *src = g_main_context_find_source_by_id (priv->notify_context,
						       priv->notify_source);
      if (src != NULL)
	g_source_destroy (src);
      priv->notify_source = 0;
    }
  if (priv->notify_context)
    g_main_context_unref (priv->notify_context);
  priv->notify_context =
    context ? g_main_context_ref (context) : ref_default_notify_context ();
  if (priv->pending != 0)
    queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

GMainContext *
st_input_get_notify_context (STInput * self)
{
  STInputPrivate *priv;
  GMainContext *ctx;

  g_return_val_if_fail (ST_IS_INPUT (self), NULL);
  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  ctx = priv->notify_context;
  if (ctx)
    g_main_context_ref (ctx);
  g_rec_mutex_unlock (&priv->lock);
  return ctx;
}

const char *
st_input_get_name (const STInput * self)
{
  STInputPrivate *priv;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), NULL);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  /* Borrowed; lock only around the pointer load. Prefer dup_name off affinity. */
  return priv->name;
}

char *
st_input_dup_name (const STInput * self)
{
  STInputPrivate *priv;
  char *r;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), NULL);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  r = g_strdup (priv->name);
  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gboolean
st_input_set_name (STInput * self, const char *name, GError ** error)
{
  STInputPrivate *priv;
  gboolean chg = FALSE;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  if (name == NULL || *name == '\0')
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "input name is required");
      return FALSE;
    }

  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  if (g_strcmp0 (priv->name, name) != 0)
    chg = TRUE;
  if (chg)
    {
      g_free (priv->name);
      priv->name = g_strdup (name);
      priv->pending |= PENDING_NAME;
      queue_notify_locked (self);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

const char *
st_input_get_description (const STInput * self)
{
  STInputPrivate *priv;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), NULL);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  return priv->descr;
}

char *
st_input_dup_description (const STInput * self)
{
  STInputPrivate *priv;
  char *r;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), NULL);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  r = g_strdup (priv->descr);
  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gboolean
st_input_set_description (STInput * self, const char *description,
			  GError ** error)
{
  STInputPrivate *priv;
  gboolean chg = FALSE;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  (void) error;

  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  if (g_strcmp0 (priv->descr, description) != 0)
    chg = TRUE;
  if (chg)
    {
      g_free (priv->descr);
      priv->descr = g_strdup (description);
      priv->pending |= PENDING_DESCRIPTION;
      queue_notify_locked (self);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

STUnit
st_input_get_unit (const STInput * self)
{
  STInputPrivate *priv;
  STUnit unit;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), ST_UNIT_NULL);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  unit = priv->unit;
  g_rec_mutex_unlock (&priv->lock);
  return unit;
}

gboolean
st_input_set_unit (STInput * self, STUnit unit, GError ** error)
{
  STInputPrivate *priv;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  (void) error;

  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  if (priv->unit != unit)
    {
      priv->unit = unit;
      priv->pending |= PENDING_UNIT;
      queue_notify_locked (self);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

gdouble
st_input_get_min (const STInput * self)
{
  STInputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), 0.0);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->min;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_input_set_min (STInput * self, gdouble min, GError ** error)
{
  STInputPrivate *priv;
  gboolean r = FALSE;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  min = snap_to_step (min, priv->step, "input min", priv->name);

  if (min <= priv->val)
    {
      if (!nearly_equal (priv->min, min, priv->step))
	{
	  priv->min = min;
	  priv->pending |= PENDING_MIN;
	  queue_notify_locked (self);
	}
      r = TRUE;
    }
  else
    g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		 "minimum value is not compatible with val");

  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gdouble
st_input_get_max (const STInput * self)
{
  STInputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), 0.0);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->max;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_input_set_max (STInput * self, gdouble max, GError ** error)
{
  STInputPrivate *priv;
  gboolean r = FALSE;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  max = snap_to_step (max, priv->step, "input max", priv->name);

  if (max >= priv->val)
    {
      if (!nearly_equal (priv->max, max, priv->step))
	{
	  priv->max = max;
	  priv->pending |= PENDING_MAX;
	  queue_notify_locked (self);
	}
      r = TRUE;
    }
  else
    g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		 "maximum value is not compatible with val");

  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gdouble
st_input_get_step (const STInput * self)
{
  STInputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), 0.0);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->step;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_input_set_step (STInput * self, gdouble step, GError ** error)
{
  STInputPrivate *priv;
  gboolean r = FALSE;
  gdouble min, max, val;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  if (ABS (step) <= DBL_MIN)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "step must be non-zero");
      g_rec_mutex_unlock (&priv->lock);
      return FALSE;
    }

  min = snap_to_step (priv->min, step, "input min", priv->name);
  max = snap_to_step (priv->max, step, "input max", priv->name);
  val = snap_to_step (priv->val, step, "input val", priv->name);

  if (min <= val && val <= max)
    {
      if (!nearly_equal (priv->min, min, step))
	{
	  priv->min = min;
	  priv->pending |= PENDING_MIN;
	}
      if (!nearly_equal (priv->max, max, step))
	{
	  priv->max = max;
	  priv->pending |= PENDING_MAX;
	}
      if (!nearly_equal (priv->val, val, step))
	{
	  priv->val = val;
	  priv->pending |= PENDING_VAL;
	}
      if (!nearly_equal (priv->step, step, step))
	{
	  priv->step = step;
	  priv->pending |= PENDING_STEP;
	}
      else
	priv->step = step;

      queue_notify_locked (self);
      r = TRUE;
    }
  else
    g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		 "input min/max/val not compatible with step after rounding");

  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gdouble
st_input_get_val (const STInput * self)
{
  STInputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), 0.0);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->val;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_input_set_val (STInput * self, gdouble val, GError ** error)
{
  STInputPrivate *priv;
  gboolean r = FALSE;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  val = snap_to_step (val, priv->step, "input val", priv->name);

  if (val >= priv->min && val <= priv->max)
    {
      if (!nearly_equal (priv->val, val, priv->step))
	{
	  priv->val = val;
	  priv->pending |= PENDING_VAL;
	  queue_notify_locked (self);
	}
      r = TRUE;
    }
  else
    g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		 "val is not compatible with min/max");

  g_rec_mutex_unlock (&priv->lock);
  return r;
}

guint64
st_input_get_flags (const STInput * self)
{
  STInputPrivate *priv;
  guint64 v;

  g_return_val_if_fail (ST_IS_INPUT ((STInput *) self), 0);
  priv = ST_INPUT_GET_PRIVATE ((STInput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->flags;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_input_set_flags (STInput * self, guint64 val, GError ** error)
{
  STInputPrivate *priv;

  g_return_val_if_fail (ST_IS_INPUT (self), FALSE);
  (void) error;

  priv = ST_INPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  if (priv->flags != val)
    {
      priv->flags = val;
      priv->pending |= PENDING_FLAGS;
      queue_notify_locked (self);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}
