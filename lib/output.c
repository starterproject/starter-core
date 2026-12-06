/*
 * libstarter-core - output.c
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
#include <starter/output.h>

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
} STOutputPrivate;

static GParamSpec *st_output_properties[N_PROPERTIES] = { NULL, };

G_DEFINE_TYPE_WITH_PRIVATE (STOutput, st_output, G_TYPE_OBJECT)
#define ST_OUTPUT_GET_PRIVATE(obj) \
    ((STOutputPrivate *) st_output_get_instance_private (ST_OUTPUT (obj)))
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
on_affinity_context (STOutputPrivate * priv)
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
emit_pending_unlocked (STOutput * self)
{
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (self);
  guint pending = priv->pending;

  priv->pending = 0;
  if (pending == 0)
    return;

  g_object_freeze_notify (G_OBJECT (self));

  if (pending & PENDING_NAME)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_NAME]);
  if (pending & PENDING_DESCRIPTION)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_DESCRIPTION]);
  if (pending & PENDING_UNIT)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_UNIT]);
  if (pending & PENDING_MIN)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_MIN]);
  if (pending & PENDING_MAX)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_MAX]);
  if (pending & PENDING_STEP)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_STEP]);
  if (pending & PENDING_VAL)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_VAL]);
  if (pending & PENDING_FLAGS)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_output_properties[PROP_FLAGS]);

  g_object_thaw_notify (G_OBJECT (self));
}

static gboolean
emit_pending_idle (gpointer data)
{
  STOutput *self = ST_OUTPUT (data);
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  priv->notify_source = 0;
  emit_pending_unlocked (self);
  g_rec_mutex_unlock (&priv->lock);

  return G_SOURCE_REMOVE;
}

static void
queue_notify_locked (STOutput * self)
{
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (self);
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
st_output_set_property (GObject * object, guint prop_id,
			const GValue * value, GParamSpec * pspec)
{
  STOutput *self = ST_OUTPUT (object);
  GError *error = NULL;

  switch (prop_id)
    {
    case PROP_NAME:
      if (!st_output_set_name (self, g_value_get_string (value), &error))
	{
	  LOGE ("set property name: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_DESCRIPTION:
      if (!st_output_set_description
	  (self, g_value_get_string (value), &error))
	{
	  LOGE ("set property description: %s",
		error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_UNIT:
      if (!st_output_set_unit
	  (self, (STUnit) g_value_get_int (value), &error))
	{
	  LOGE ("set property unit: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_MIN:
      if (!st_output_set_min (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property min: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_MAX:
      if (!st_output_set_max (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property max: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_STEP:
      if (!st_output_set_step (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property step: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_VAL:
      if (!st_output_set_val (self, g_value_get_double (value), &error))
	{
	  LOGE ("set property val: %s", error ? error->message : "failed");
	  g_clear_error (&error);
	}
      break;
    case PROP_FLAGS:
      if (!st_output_set_flags (self, g_value_get_uint64 (value), &error))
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
st_output_get_property (GObject * object, guint prop_id, GValue * value,
			GParamSpec * pspec)
{
  STOutput *self = ST_OUTPUT (object);
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (self);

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
st_output_dispose (GObject * object)
{
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (object);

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

  G_OBJECT_CLASS (st_output_parent_class)->dispose (object);
}

static void
st_output_finalize (GObject * object)
{
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (object);

  LOGD ("finalize STOutput %p", object);

  g_free (priv->name);
  g_free (priv->descr);
  if (priv->notify_context)
    g_main_context_unref (priv->notify_context);
  g_rec_mutex_clear (&priv->lock);

  G_OBJECT_CLASS (st_output_parent_class)->finalize (object);
}

static void
st_output_class_init (STOutputClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->set_property = st_output_set_property;
  gobject_class->get_property = st_output_get_property;
  gobject_class->dispose = st_output_dispose;
  gobject_class->finalize = st_output_finalize;

  st_output_properties[PROP_NAME] =
    g_param_spec_string ("name", "Name", "Output name",
			 NULL, G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_DESCRIPTION] =
    g_param_spec_string ("description", "Description", "Output description",
			 NULL, G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_UNIT] =
    g_param_spec_int ("unit", "Unit", "Engineering unit",
		      ST_UNIT_NULL, ST_UNIT_N_UNITS - 1, ST_UNIT_NULL,
		      G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
		      G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_MIN] =
    g_param_spec_double ("min", "Min", "Minimum value",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 0.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_MAX] =
    g_param_spec_double ("max", "Max", "Maximum value",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 0.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_STEP] =
    g_param_spec_double ("step", "Step", "Value step",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 1.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_VAL] =
    g_param_spec_double ("val", "Val", "Current value",
			 -G_MAXDOUBLE, G_MAXDOUBLE, 0.0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);
  st_output_properties[PROP_FLAGS] =
    g_param_spec_uint64 ("flags", "Flags", "I/O flags",
			 0, G_MAXUINT64, 0,
			 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
			 G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (gobject_class, N_PROPERTIES,
				     st_output_properties);
}

static void
st_output_init (STOutput * self)
{
  STOutputPrivate *priv = ST_OUTPUT_GET_PRIVATE (self);

  g_rec_mutex_init (&priv->lock);
  priv->notify_context = ref_default_notify_context ();
  priv->notify_source = 0;
  priv->pending = 0;
}

STOutput *
st_output_new (const gchar * name, const gchar * description, STUnit unit,
	       gdouble min, gdouble max, gdouble step, gdouble val,
	       guint64 flags, GError ** error)
{
  STOutput *r;
  STOutputPrivate *priv;

  if (name == NULL || *name == '\0')
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "output name is required");
      LOGE ("st_output_new: name is required");
      return NULL;
    }

  if (ABS (step) <= DBL_MIN)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "output step must be non-zero");
      LOGE ("st_output_new: step must be non-zero (name=%s)", name);
      return NULL;
    }

  min = snap_to_step (min, step, "output min", name);
  max = snap_to_step (max, step, "output max", name);
  val = snap_to_step (val, step, "output val", name);

  if (!(min <= val && val <= max))
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "output min/max/val not compatible after step snap");
      LOGE ("st_output_new: range invalid for %s (min=%g max=%g val=%g)",
	    name, min, max, val);
      return NULL;
    }

  r = g_object_new (ST_TYPE_OUTPUT, NULL);
  priv = ST_OUTPUT_GET_PRIVATE (r);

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

STOutput *
st_output_dup (const STOutput * self)
{
  STOutput *r;
  STOutputPrivate *priv;
  STOutputPrivate *xpriv;
  gchar *name;
  gchar *descr;
  STUnit unit;
  gdouble min, max, step, val;
  guint64 flags;
  GMainContext *ctx;
  GError *error = NULL;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), NULL);

  xpriv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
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

  r = st_output_new (name, descr, unit, min, max, step, val, flags, &error);
  g_free (name);
  g_free (descr);
  if (r == NULL)
    {
      LOGE ("st_output_dup failed: %s", error ? error->message : "?");
      g_clear_error (&error);
      if (ctx)
	g_main_context_unref (ctx);
      return NULL;
    }

  if (ctx)
    {
      st_output_set_notify_context (r, ctx);
      g_main_context_unref (ctx);
    }

  return r;
}

void
st_output_set_notify_context (STOutput * self, GMainContext * context)
{
  STOutputPrivate *priv;

  g_return_if_fail (ST_IS_OUTPUT (self));
  priv = ST_OUTPUT_GET_PRIVATE (self);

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
st_output_get_notify_context (STOutput * self)
{
  STOutputPrivate *priv;
  GMainContext *ctx;

  g_return_val_if_fail (ST_IS_OUTPUT (self), NULL);
  priv = ST_OUTPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);
  ctx = priv->notify_context;
  if (ctx)
    g_main_context_ref (ctx);
  g_rec_mutex_unlock (&priv->lock);
  return ctx;
}

const char *
st_output_get_name (const STOutput * self)
{
  STOutputPrivate *priv;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), NULL);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  return priv->name;
}

char *
st_output_dup_name (const STOutput * self)
{
  STOutputPrivate *priv;
  char *r;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), NULL);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  r = g_strdup (priv->name);
  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gboolean
st_output_set_name (STOutput * self, const char *name, GError ** error)
{
  STOutputPrivate *priv;
  gboolean chg = FALSE;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  if (name == NULL || *name == '\0')
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "output name is required");
      return FALSE;
    }

  priv = ST_OUTPUT_GET_PRIVATE (self);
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
st_output_get_description (const STOutput * self)
{
  STOutputPrivate *priv;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), NULL);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  return priv->descr;
}

char *
st_output_dup_description (const STOutput * self)
{
  STOutputPrivate *priv;
  char *r;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), NULL);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  r = g_strdup (priv->descr);
  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gboolean
st_output_set_description (STOutput * self, const char *description,
			   GError ** error)
{
  STOutputPrivate *priv;
  gboolean chg = FALSE;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  (void) error;

  priv = ST_OUTPUT_GET_PRIVATE (self);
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
st_output_get_unit (const STOutput * self)
{
  STOutputPrivate *priv;
  STUnit unit;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), ST_UNIT_NULL);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  unit = priv->unit;
  g_rec_mutex_unlock (&priv->lock);
  return unit;
}

gboolean
st_output_set_unit (STOutput * self, STUnit unit, GError ** error)
{
  STOutputPrivate *priv;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  (void) error;

  priv = ST_OUTPUT_GET_PRIVATE (self);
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
st_output_get_min (const STOutput * self)
{
  STOutputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), 0.0);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->min;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_output_set_min (STOutput * self, gdouble min, GError ** error)
{
  STOutputPrivate *priv;
  gboolean r = FALSE;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  priv = ST_OUTPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  min = snap_to_step (min, priv->step, "output min", priv->name);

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
st_output_get_max (const STOutput * self)
{
  STOutputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), 0.0);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->max;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_output_set_max (STOutput * self, gdouble max, GError ** error)
{
  STOutputPrivate *priv;
  gboolean r = FALSE;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  priv = ST_OUTPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  max = snap_to_step (max, priv->step, "output max", priv->name);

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
st_output_get_step (const STOutput * self)
{
  STOutputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), 0.0);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->step;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_output_set_step (STOutput * self, gdouble step, GError ** error)
{
  STOutputPrivate *priv;
  gboolean r = FALSE;
  gdouble min, max, val;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  priv = ST_OUTPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  if (ABS (step) <= DBL_MIN)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_VALUE,
		   "step must be non-zero");
      g_rec_mutex_unlock (&priv->lock);
      return FALSE;
    }

  min = snap_to_step (priv->min, step, "output min", priv->name);
  max = snap_to_step (priv->max, step, "output max", priv->name);
  val = snap_to_step (priv->val, step, "output val", priv->name);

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
		 "output min/max/val not compatible with step after rounding");

  g_rec_mutex_unlock (&priv->lock);
  return r;
}

gdouble
st_output_get_val (const STOutput * self)
{
  STOutputPrivate *priv;
  gdouble v;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), 0.0);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->val;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_output_set_val (STOutput * self, gdouble val, GError ** error)
{
  STOutputPrivate *priv;
  gboolean r = FALSE;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  priv = ST_OUTPUT_GET_PRIVATE (self);
  g_rec_mutex_lock (&priv->lock);

  val = snap_to_step (val, priv->step, "output val", priv->name);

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
st_output_get_flags (const STOutput * self)
{
  STOutputPrivate *priv;
  guint64 v;

  g_return_val_if_fail (ST_IS_OUTPUT ((STOutput *) self), 0);
  priv = ST_OUTPUT_GET_PRIVATE ((STOutput *) self);
  g_rec_mutex_lock (&priv->lock);
  v = priv->flags;
  g_rec_mutex_unlock (&priv->lock);
  return v;
}

gboolean
st_output_set_flags (STOutput * self, guint64 val, GError ** error)
{
  STOutputPrivate *priv;

  g_return_val_if_fail (ST_IS_OUTPUT (self), FALSE);
  (void) error;

  priv = ST_OUTPUT_GET_PRIVATE (self);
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
