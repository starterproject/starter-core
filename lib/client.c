/*
 * libstarter-core - client.c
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
#include <gio/gio.h>

#include <starter/error.h>
#include <starter/stats.h>
#include <starter/client.h>
#include <starter/service-dbus.h>
#include <starter/input.h>
#include <starter/output.h>

#include "starter-service-generated.h"
#include "internals.h"

/* Bound peer RPC so a hung STCS cannot freeze the engine thread forever. */
#define ST_CLIENT_DBUS_TIMEOUT_MS 5000

typedef enum
{
  SIGNAL_STATE_CHANGED,
  SIGNAL_CONNECTED,
  SIGNAL_DISCONNECTED,
  SIGNAL_CONNECTION_FAILED,
  SIGNAL_IO_LIST_CHANGED,
  SIGNAL_AUTHENTICATED,
  SIGNAL_SERVICE_INFO,
  SIGNAL_INPUT_CHANGED,
  SIGNAL_OUTPUT_CHANGED,
  SIGNAL_STATS_CHANGED,
  N_SIGNALS
} STClientSignal;

static guint st_client_signals[N_SIGNALS];

typedef struct
{
  GRecMutex lock;
  GMainContext *notify_context;
  gchar *auth_token;
  gchar *peer_address;
  gchar *service_name;
  STVersion service_version;
  gboolean service_version_valid;
  GDBusConnection *connection;
  StService *proxy;
  gulong input_changed_sid;
  gulong output_changed_sid;
  gulong stats_changed_sid;
  gulong io_list_changed_sid;
  gulong connection_closed_sid;
  GPtrArray *inputs;
  GPtrArray *outputs;
  STStats *stats;
  STClientState state;
  GCancellable *start_cancellable;
  gboolean disposing;
} STClientPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (STClient, st_client, G_TYPE_OBJECT)
#define ST_CLIENT_GET_PRIVATE(obj) \
  ((STClientPrivate *) st_client_get_instance_private (ST_CLIENT (obj)))
     typedef struct
     {
       STClient *self;
       guint signal_id;
       STClientState state;
       gboolean flag;
       gboolean inputs_changed;
       gboolean outputs_changed;
       gchar *text;
       GObject *object;
       gint major;
       gint minor;
       gint micro;
     } ClientEmitJob;

     typedef struct
     {
       STClient *self;
       GVariant *variant;
     } ClientVariantJob;

     typedef struct
     {
       STClient *self;
       gboolean inputs_changed;
       gboolean outputs_changed;
     } ClientIoListJob;

     static GMainContext *ref_default_notify_context (void)
{
  GMainContext *ctx = g_main_context_ref_thread_default ();

  if (ctx == NULL)
    ctx = g_main_context_ref (g_main_context_default ());
  return ctx;
}

static GMainContext *
client_notify_context (STClientPrivate * priv)
{
  return priv->notify_context != NULL
    ? priv->notify_context : g_main_context_default ();
}

static void
client_emit_do (STClient * self, guint signal_id, STClientState state,
		gboolean flag, gboolean inputs_changed,
		gboolean outputs_changed, const gchar * text,
		GObject * object, gint major, gint minor, gint micro)
{
  switch (signal_id)
    {
    case SIGNAL_STATE_CHANGED:
      g_signal_emit (self, st_client_signals[SIGNAL_STATE_CHANGED], 0, state);
      break;
    case SIGNAL_CONNECTED:
      g_signal_emit (self, st_client_signals[SIGNAL_CONNECTED], 0,
		     text != NULL ? text : "");
      break;
    case SIGNAL_DISCONNECTED:
      g_signal_emit (self, st_client_signals[SIGNAL_DISCONNECTED], 0, flag);
      break;
    case SIGNAL_CONNECTION_FAILED:
      g_signal_emit (self, st_client_signals[SIGNAL_CONNECTION_FAILED], 0,
		     text != NULL ? text : "");
      break;
    case SIGNAL_IO_LIST_CHANGED:
      g_signal_emit (self, st_client_signals[SIGNAL_IO_LIST_CHANGED], 0,
		     inputs_changed, outputs_changed);
      break;
    case SIGNAL_AUTHENTICATED:
      g_signal_emit (self, st_client_signals[SIGNAL_AUTHENTICATED], 0);
      break;
    case SIGNAL_SERVICE_INFO:
      g_signal_emit (self, st_client_signals[SIGNAL_SERVICE_INFO], 0,
		     text != NULL ? text : "", major, minor, micro);
      break;
    case SIGNAL_INPUT_CHANGED:
      g_signal_emit (self, st_client_signals[SIGNAL_INPUT_CHANGED], 0,
		     object);
      break;
    case SIGNAL_OUTPUT_CHANGED:
      g_signal_emit (self, st_client_signals[SIGNAL_OUTPUT_CHANGED], 0,
		     object);
      break;
    case SIGNAL_STATS_CHANGED:
      g_signal_emit (self, st_client_signals[SIGNAL_STATS_CHANGED], 0,
		     object);
      break;
    default:
      break;
    }
}

static gboolean
client_emit_idle (gpointer user_data)
{
  ClientEmitJob *job = user_data;

  client_emit_do (job->self, job->signal_id, job->state, job->flag,
		  job->inputs_changed, job->outputs_changed, job->text,
		  job->object, job->major, job->minor, job->micro);

  g_object_unref (job->self);
  g_free (job->text);
  g_clear_object (&job->object);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static void
client_emit_signal_full (STClient * self, guint signal_id,
			 STClientState state, gboolean flag,
			 gboolean inputs_changed, gboolean outputs_changed,
			 const gchar * text, GObject * object, gint major,
			 gint minor, gint micro)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GMainContext *ctx = client_notify_context (priv);

  if (priv->disposing)
    return;

  if (g_main_context_is_owner (ctx))
    {
      client_emit_do (self, signal_id, state, flag, inputs_changed,
		      outputs_changed, text, object, major, minor, micro);
      return;
    }

  {
    ClientEmitJob *job = g_new0 (ClientEmitJob, 1);

    job->self = g_object_ref (self);
    job->signal_id = signal_id;
    job->state = state;
    job->flag = flag;
    job->inputs_changed = inputs_changed;
    job->outputs_changed = outputs_changed;
    job->text = text != NULL ? g_strdup (text) : NULL;
    job->object = object != NULL ? g_object_ref (object) : NULL;
    job->major = major;
    job->minor = minor;
    job->micro = micro;
    g_main_context_invoke (ctx, client_emit_idle, job);
  }
}

static void
client_emit_signal (STClient * self, guint signal_id, STClientState state,
		    gboolean flag, gboolean inputs_changed,
		    gboolean outputs_changed, const gchar * text)
{
  client_emit_signal_full (self, signal_id, state, flag, inputs_changed,
			   outputs_changed, text, NULL, 0, 0, 0);
}

static void
client_emit_object (STClient * self, guint signal_id, GObject * object)
{
  if (object == NULL)
    return;
  client_emit_signal_full (self, signal_id, 0, FALSE, FALSE, FALSE, NULL,
			   object, 0, 0, 0);
}

static void
client_emit_service_info (STClient * self, const gchar * name, gint major,
			  gint minor, gint micro)
{
  client_emit_signal_full (self, SIGNAL_SERVICE_INFO, 0, FALSE, FALSE, FALSE,
			   name, NULL, major, minor, micro);
}

static void
client_clear_service_cache (STClientPrivate * priv)
{
  g_clear_pointer (&priv->service_name, g_free);
  memset (&priv->service_version, 0, sizeof (priv->service_version));
  priv->service_version_valid = FALSE;
}

static void
client_set_state (STClient * self, STClientState state)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  STClientState prev;

  g_rec_mutex_lock (&priv->lock);
  prev = priv->state;
  priv->state = state;
  g_rec_mutex_unlock (&priv->lock);

  if (prev != state)
    client_emit_signal (self, SIGNAL_STATE_CHANGED, state, FALSE, FALSE,
			FALSE, NULL);
}

static gpointer
copy_st_input (gconstpointer src, gpointer user_data)
{
  (void) user_data;
  return st_input_dup (src);
}

static gpointer
copy_st_output (gconstpointer src, gpointer user_data)
{
  (void) user_data;
  return st_output_dup (src);
}

static void
client_apply_io_notify_context (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  guint i;

  g_rec_mutex_lock (&priv->lock);
  if (priv->notify_context != NULL)
    {
      for (i = 0; i < priv->inputs->len; i++)
	st_input_set_notify_context (priv->inputs->pdata[i],
				     priv->notify_context);
      for (i = 0; i < priv->outputs->len; i++)
	st_output_set_notify_context (priv->outputs->pdata[i],
				      priv->notify_context);
    }
  g_rec_mutex_unlock (&priv->lock);
}

static gboolean
apply_input_entry (STClient * self, GVariant * entry)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gchar *name;
  GVariant *tuple_variant;
  gchar *descr;
  gint unit;
  gdouble min, max, step, val;
  guint64 flags;
  guint i;
  gboolean found = FALSE;
  STInput *changed = NULL;

  g_variant_get (entry, "{s@(siddddt)}", &name, &tuple_variant);
  g_variant_get (tuple_variant, "(siddddt)", &descr, &unit, &min, &max,
		 &step, &val, &flags);
  g_variant_unref (tuple_variant);

  g_rec_mutex_lock (&priv->lock);
  for (i = 0; i < priv->inputs->len; i++)
    {
      STInput *in = priv->inputs->pdata[i];

      if ((
	    {
	    gchar * _st_n = st_input_dup_name (in);
	    int _st_r = g_strcmp0 (name, _st_n);
	    g_free (_st_n); _st_r;}) == 0)
	{
	  GError *error = NULL;

	  found = TRUE;
	  if (!st_input_set_description (in, descr, &error))
	    {
	      LOGE ("error set input description: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_input_set_unit (in, unit, &error))
	    {
	      LOGE ("error set input unit: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_input_set_min (in, min, &error))
	    {
	      LOGE ("error set input min: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_input_set_max (in, max, &error))
	    {
	      LOGE ("error set input max: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_input_set_step (in, step, &error))
	    {
	      LOGE ("error set input step: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_input_set_val (in, val, &error))
	    {
	      LOGE ("error set input val: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_input_set_flags (in, flags, &error))
	    {
	      LOGE ("error set input flags: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  changed = g_object_ref (in);
	  break;
	}
    }
  g_rec_mutex_unlock (&priv->lock);

  g_free (name);
  g_free (descr);
  if (!found)
    LOGD ("input-changed for unknown peer input");
  else
    {
      client_emit_object (self, SIGNAL_INPUT_CHANGED, G_OBJECT (changed));
      g_object_unref (changed);
    }

  return found;
}

static gboolean
apply_output_entry (STClient * self, GVariant * entry)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gchar *name;
  GVariant *tuple_variant;
  gchar *descr;
  gint unit;
  gdouble min, max, step, val;
  guint64 flags;
  guint i;
  gboolean found = FALSE;
  STOutput *changed = NULL;

  g_variant_get (entry, "{s@(siddddt)}", &name, &tuple_variant);
  g_variant_get (tuple_variant, "(siddddt)", &descr, &unit, &min, &max,
		 &step, &val, &flags);
  g_variant_unref (tuple_variant);

  g_rec_mutex_lock (&priv->lock);
  for (i = 0; i < priv->outputs->len; i++)
    {
      STOutput *out = priv->outputs->pdata[i];

      if ((
	    {
	    gchar * _st_n = st_output_dup_name (out);
	    int _st_r = g_strcmp0 (name, _st_n);
	    g_free (_st_n); _st_r;}) == 0)
	{
	  GError *error = NULL;

	  found = TRUE;
	  if (!st_output_set_description (out, descr, &error))
	    {
	      LOGE ("error set output description: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_output_set_unit (out, unit, &error))
	    {
	      LOGE ("error set output unit: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_output_set_min (out, min, &error))
	    {
	      LOGE ("error set output min: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_output_set_max (out, max, &error))
	    {
	      LOGE ("error set output max: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_output_set_step (out, step, &error))
	    {
	      LOGE ("error set output step: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_output_set_val (out, val, &error))
	    {
	      LOGE ("error set output val: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  if (!st_output_set_flags (out, flags, &error))
	    {
	      LOGE ("error set output flags: %s",
		    error ? error->message : "unknown error");
	      g_clear_error (&error);
	    }
	  changed = g_object_ref (out);
	  break;
	}
    }
  g_rec_mutex_unlock (&priv->lock);

  g_free (name);
  g_free (descr);
  if (!found)
    LOGD ("output-changed for unknown peer output");
  else
    {
      client_emit_object (self, SIGNAL_OUTPUT_CHANGED, G_OBJECT (changed));
      g_object_unref (changed);
    }

  return found;
}

static gboolean
apply_stats_variant (STClient * self, GVariant * stats_var)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  const gchar *signature;
  gchar *name;
  STStatsEntry vmsize, vmrss, vmswap, io_read, io_write;
  STStatsEntry priority, threads, icswitch, cpu;
  STStats *changed = NULL;

  signature = g_variant_get_type_string (stats_var);
  if (g_strcmp0 (signature, "(sddddddddddddddddddddddddddd)") != 0)
    {
      LOGE ("bad stats variant signature: %s", signature);
      return FALSE;
    }

  g_variant_get (stats_var,
		 "(sddddddddddddddddddddddddddd)",
		 &name,
		 &vmsize.min, &vmsize.max, &vmsize.last,
		 &vmrss.min, &vmrss.max, &vmrss.last,
		 &vmswap.min, &vmswap.max, &vmswap.last,
		 &io_read.min, &io_read.max, &io_read.last,
		 &io_write.min, &io_write.max, &io_write.last,
		 &priority.min, &priority.max, &priority.last,
		 &threads.min, &threads.max, &threads.last,
		 &icswitch.min, &icswitch.max, &icswitch.last,
		 &cpu.min, &cpu.max, &cpu.last);

  g_rec_mutex_lock (&priv->lock);
  st_stats_set_full (priv->stats, name, &vmsize, &vmrss, &vmswap,
		     &io_read, &io_write, &priority, &threads, &icswitch,
		     &cpu);
  changed = g_object_ref (priv->stats);
  g_rec_mutex_unlock (&priv->lock);
  g_free (name);

  client_emit_object (self, SIGNAL_STATS_CHANGED, G_OBJECT (changed));
  g_object_unref (changed);
  return TRUE;
}

static gboolean
apply_inputs_map (STClient * self, GVariant * map_variant, GError ** error)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  const gchar *signature;
  GVariantIter iter;
  GVariant *key_value_pair;

  signature = g_variant_get_type_string (map_variant);
  if (g_strcmp0 (signature, "a{s(siddddt)}") != 0)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_RESPONSE,
		   "bad inputs signature: %s", signature);
      return FALSE;
    }

  g_variant_iter_init (&iter, map_variant);
  g_rec_mutex_lock (&priv->lock);
  g_ptr_array_set_size (priv->inputs, 0);

  while ((key_value_pair = g_variant_iter_next_value (&iter)))
    {
      gchar *name;
      gchar *description;
      STUnit unit;
      gdouble min, max, step, val;
      guint64 flags;
      GError *local_error = NULL;
      STInput *in;

      g_variant_get (key_value_pair, "{s(siddddt)}", &name,
		     &description, &unit, &min, &max, &step, &val, &flags);

      LOGD
	("found input with: name: %s, description: %s, unit: %d, min: %lf, max: %lf, step: %lf, val: %lf, flags: %"
	 PRIu64, name, description, unit, min, max, step, val, flags);

      in = st_input_new (name, description, unit, min, max, step, val,
			 flags, &local_error);
      if (in == NULL)
	{
	  LOGE ("skip bad peer input %s: %s", name,
		local_error ? local_error->message : "?");
	  g_clear_error (&local_error);
	}
      else
	{
	  if (priv->notify_context != NULL)
	    st_input_set_notify_context (in, priv->notify_context);
	  g_ptr_array_add (priv->inputs, in);
	}

      g_free (name);
      g_free (description);
      g_variant_unref (key_value_pair);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
apply_outputs_map (STClient * self, GVariant * map_variant, GError ** error)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  const gchar *signature;
  GVariantIter iter;
  GVariant *key_value_pair;

  signature = g_variant_get_type_string (map_variant);
  if (g_strcmp0 (signature, "a{s(siddddt)}") != 0)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_INVALID_RESPONSE,
		   "bad outputs signature: %s", signature);
      return FALSE;
    }

  g_variant_iter_init (&iter, map_variant);
  g_rec_mutex_lock (&priv->lock);
  g_ptr_array_set_size (priv->outputs, 0);

  while ((key_value_pair = g_variant_iter_next_value (&iter)))
    {
      gchar *name;
      gchar *description;
      STUnit unit;
      gdouble min, max, step, val;
      guint64 flags;
      GError *local_error = NULL;
      STOutput *out;

      g_variant_get (key_value_pair, "{s(siddddt)}", &name,
		     &description, &unit, &min, &max, &step, &val, &flags);

      LOGD
	("found output with: name: %s, description: %s, unit: %d, min: %lf, max: %lf, step: %lf, val: %lf, flags: %"
	 PRIu64, name, description, unit, min, max, step, val, flags);

      out = st_output_new (name, description, unit, min, max, step, val,
			   flags, &local_error);
      if (out == NULL)
	{
	  LOGE ("skip bad peer output %s: %s", name,
		local_error ? local_error->message : "?");
	  g_clear_error (&local_error);
	}
      else
	{
	  if (priv->notify_context != NULL)
	    st_output_set_notify_context (out, priv->notify_context);
	  g_ptr_array_add (priv->outputs, out);
	}

      g_free (name);
      g_free (description);
      g_variant_unref (key_value_pair);
    }
  g_rec_mutex_unlock (&priv->lock);
  return TRUE;
}

static gboolean
client_refresh_inputs (STClient * self, GCancellable * cancellable)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GVariant *inputs = NULL;
  GError *error = NULL;

  if (priv->proxy == NULL)
    return FALSE;

  if (!st_service_call_get_inputs_sync (priv->proxy, &inputs, cancellable,
					&error))
    {
      LOGE ("GetInputs after io-list-changed failed: %s",
	    error ? error->message : "?");
      g_clear_error (&error);
      return FALSE;
    }

  if (!apply_inputs_map (self, inputs, &error))
    {
      LOGE ("apply inputs map failed: %s", error ? error->message : "?");
      g_clear_error (&error);
      g_variant_unref (inputs);
      return FALSE;
    }

  g_variant_unref (inputs);
  return TRUE;
}

static gboolean
client_refresh_outputs (STClient * self, GCancellable * cancellable)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GVariant *outputs = NULL;
  GError *error = NULL;

  if (priv->proxy == NULL)
    return FALSE;

  if (!st_service_call_get_outputs_sync (priv->proxy, &outputs, cancellable,
					 &error))
    {
      LOGE ("GetOutputs after io-list-changed failed: %s",
	    error ? error->message : "?");
      g_clear_error (&error);
      return FALSE;
    }

  if (!apply_outputs_map (self, outputs, &error))
    {
      LOGE ("apply outputs map failed: %s", error ? error->message : "?");
      g_clear_error (&error);
      g_variant_unref (outputs);
      return FALSE;
    }

  g_variant_unref (outputs);
  return TRUE;
}

static gboolean
client_variant_idle (gpointer user_data)
{
  ClientVariantJob *job = user_data;

  if (job->variant != NULL)
    apply_stats_variant (job->self, job->variant);

  g_variant_unref (job->variant);
  g_object_unref (job->self);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static gboolean
client_input_changed_idle (gpointer user_data)
{
  ClientVariantJob *job = user_data;

  if (job->variant != NULL)
    apply_input_entry (job->self, job->variant);

  g_variant_unref (job->variant);
  g_object_unref (job->self);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static gboolean
client_output_changed_idle (gpointer user_data)
{
  ClientVariantJob *job = user_data;

  if (job->variant != NULL)
    apply_output_entry (job->self, job->variant);

  g_variant_unref (job->variant);
  g_object_unref (job->self);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static gboolean
client_io_list_idle (gpointer user_data)
{
  ClientIoListJob *job = user_data;
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (job->self);
  GCancellable *cancellable;

  cancellable = priv->start_cancellable;
  if (cancellable != NULL)
    g_object_ref (cancellable);

  if (job->inputs_changed)
    client_refresh_inputs (job->self, cancellable);
  if (job->outputs_changed)
    client_refresh_outputs (job->self, cancellable);

  client_emit_signal (job->self, SIGNAL_IO_LIST_CHANGED, 0, FALSE,
		      job->inputs_changed, job->outputs_changed, NULL);

  g_clear_object (&cancellable);
  g_object_unref (job->self);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static void
client_dispatch_variant (STClient * self, GVariant * variant,
			 GSourceFunc idle_cb)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  ClientVariantJob *job;
  GMainContext *ctx = client_notify_context (priv);

  job = g_new0 (ClientVariantJob, 1);
  job->self = g_object_ref (self);
  job->variant = g_variant_ref (variant);

  if (g_main_context_is_owner (ctx))
    idle_cb (job);
  else
    g_main_context_invoke (ctx, idle_cb, job);
}

static void
on_proxy_input_changed (StService * proxy, GVariant * arg_object,
			gpointer user_data)
{
  STClient *self = user_data;

  (void) proxy;
  if (arg_object == NULL)
    {
      LOGE ("input-changed signal without payload");
      return;
    }
  client_dispatch_variant (self, arg_object, client_input_changed_idle);
}

static void
on_proxy_output_changed (StService * proxy, GVariant * arg_object,
			 gpointer user_data)
{
  STClient *self = user_data;

  (void) proxy;
  if (arg_object == NULL)
    {
      LOGE ("output-changed signal without payload");
      return;
    }
  client_dispatch_variant (self, arg_object, client_output_changed_idle);
}

static void
on_proxy_stats_changed (StService * proxy, GVariant * arg_object,
			gpointer user_data)
{
  STClient *self = user_data;

  (void) proxy;
  if (arg_object == NULL)
    {
      LOGE ("stats-changed signal without payload");
      return;
    }
  client_dispatch_variant (self, arg_object, client_variant_idle);
}

static void
on_proxy_io_list_changed (StService * proxy, gboolean inputs_changed,
			  gboolean outputs_changed, gpointer user_data)
{
  STClient *self = user_data;
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  ClientIoListJob *job;
  GMainContext *ctx = client_notify_context (priv);

  (void) proxy;

  job = g_new0 (ClientIoListJob, 1);
  job->self = g_object_ref (self);
  job->inputs_changed = inputs_changed;
  job->outputs_changed = outputs_changed;

  if (g_main_context_is_owner (ctx))
    client_io_list_idle (job);
  else
    g_main_context_invoke (ctx, client_io_list_idle, job);
}

static void
client_disconnect_proxy_signals (STClientPrivate * priv)
{
  if (priv->proxy == NULL)
    return;

  if (priv->input_changed_sid != 0)
    {
      g_signal_handler_disconnect (priv->proxy, priv->input_changed_sid);
      priv->input_changed_sid = 0;
    }
  if (priv->output_changed_sid != 0)
    {
      g_signal_handler_disconnect (priv->proxy, priv->output_changed_sid);
      priv->output_changed_sid = 0;
    }
  if (priv->stats_changed_sid != 0)
    {
      g_signal_handler_disconnect (priv->proxy, priv->stats_changed_sid);
      priv->stats_changed_sid = 0;
    }
  if (priv->io_list_changed_sid != 0)
    {
      g_signal_handler_disconnect (priv->proxy, priv->io_list_changed_sid);
      priv->io_list_changed_sid = 0;
    }
}

static void
client_subscribe_proxy_signals (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  if (priv->proxy == NULL)
    return;

  priv->input_changed_sid =
    g_signal_connect (priv->proxy, "input-changed",
		      G_CALLBACK (on_proxy_input_changed), self);
  priv->output_changed_sid =
    g_signal_connect (priv->proxy, "output-changed",
		      G_CALLBACK (on_proxy_output_changed), self);
  priv->stats_changed_sid =
    g_signal_connect (priv->proxy, "stats-changed",
		      G_CALLBACK (on_proxy_stats_changed), self);
  priv->io_list_changed_sid =
    g_signal_connect (priv->proxy, "io-list-changed",
		      G_CALLBACK (on_proxy_io_list_changed), self);

  LOGD ("proxy signals connected");
}

static gboolean
client_teardown_connection (STClient * self, gboolean emit_disconnected,
			    gboolean remote_vanished)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gboolean was_ready;

  g_rec_mutex_lock (&priv->lock);
  was_ready = (priv->state == ST_CLIENT_STATE_READY);

  client_disconnect_proxy_signals (priv);

  if (priv->connection != NULL && priv->connection_closed_sid != 0)
    {
      g_signal_handler_disconnect (priv->connection,
				   priv->connection_closed_sid);
      priv->connection_closed_sid = 0;
    }

  g_clear_object (&priv->proxy);
  g_clear_object (&priv->connection);
  client_clear_service_cache (priv);

  g_ptr_array_set_size (priv->inputs, 0);
  g_ptr_array_set_size (priv->outputs, 0);
  g_rec_mutex_unlock (&priv->lock);

  if (was_ready && emit_disconnected)
    client_emit_signal (self, SIGNAL_DISCONNECTED, 0, remote_vanished,
			FALSE, FALSE, NULL);

  return was_ready;
}

static void
on_connection_closed (GDBusConnection * connection,
		      gboolean remote_peer_vanished, GError * error,
		      gpointer user_data)
{
  STClient *self = user_data;

  (void) connection;
  if (error != NULL)
    LOGD ("peer dbus connection closed: %s", error->message);
  else
    LOGD ("peer dbus connection closed (remote_vanished=%d)",
	  remote_peer_vanished);

  if (client_teardown_connection (self, TRUE, remote_peer_vanished))
    client_set_state (self, ST_CLIENT_STATE_FAILED);
}

static gboolean
client_authenticate (STClient * self, GCancellable * cancellable,
		     GError ** error)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gboolean ok = FALSE;
  gchar *token = NULL;

  g_rec_mutex_lock (&priv->lock);
  if (priv->auth_token != NULL && priv->auth_token[0] != '\0')
    token = g_strdup (priv->auth_token);
  g_rec_mutex_unlock (&priv->lock);

  if (token == NULL)
    return TRUE;

  if (!st_service_call_authenticate_sync (priv->proxy, token, &ok,
					  cancellable, error))
    {
      g_free (token);
      return FALSE;
    }
  g_free (token);

  if (!ok)
    {
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM,
			   "peer authentication rejected");
      return FALSE;
    }

  client_emit_signal (self, SIGNAL_AUTHENTICATED, 0, FALSE, FALSE, FALSE,
		      NULL);
  return TRUE;
}

static void
client_fetch_service_info (STClient * self, GCancellable * cancellable)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gchar *name = NULL;
  GVariant *version = NULL;
  GError *error = NULL;
  gint major = 0, minor = 0, micro = 0;

  if (!st_service_call_get_name_sync (priv->proxy, &name, cancellable,
				      &error))
    {
      LOGD ("GetName failed during bootstrap: %s",
	    error ? error->message : "?");
      g_clear_error (&error);
      return;
    }

  if (!st_service_call_get_version_sync (priv->proxy, &version, cancellable,
					 &error))
    {
      LOGD ("GetVersion failed during bootstrap: %s",
	    error ? error->message : "?");
      g_clear_error (&error);
      g_free (name);
      return;
    }

  if (version == NULL
      || !g_variant_is_of_type (version, G_VARIANT_TYPE ("(iii)")))
    {
      LOGD ("GetVersion returned unexpected type");
      g_clear_pointer (&version, g_variant_unref);
      g_free (name);
      return;
    }

  g_variant_get (version, "(iii)", &major, &minor, &micro);
  g_variant_unref (version);

  g_rec_mutex_lock (&priv->lock);
  g_free (priv->service_name);
  priv->service_name = g_strdup (name != NULL ? name : "");
  priv->service_version.major = (guint8) major;
  priv->service_version.minor = (guint8) minor;
  priv->service_version.micro = (guint8) micro;
  priv->service_version_valid = TRUE;
  g_rec_mutex_unlock (&priv->lock);

  client_emit_service_info (self, name != NULL ? name : "", major, minor,
			    micro);
  g_free (name);
}

static gboolean
client_fetch_snapshot (STClient * self, GCancellable * cancellable,
		       GError ** error)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GVariant *inputs = NULL;
  GVariant *outputs = NULL;
  GVariant *stats = NULL;

  if (!st_service_call_get_inputs_sync (priv->proxy, &inputs, cancellable,
					error))
    return FALSE;
  if (!apply_inputs_map (self, inputs, error))
    {
      g_variant_unref (inputs);
      return FALSE;
    }
  g_variant_unref (inputs);

  if (!st_service_call_get_outputs_sync (priv->proxy, &outputs, cancellable,
					 error))
    return FALSE;
  if (!apply_outputs_map (self, outputs, error))
    {
      g_variant_unref (outputs);
      return FALSE;
    }
  g_variant_unref (outputs);

  if (!st_service_call_get_stats_sync (priv->proxy, &stats, cancellable,
				       error))
    return FALSE;
  if (!apply_stats_variant (self, stats))
    {
      g_variant_unref (stats);
      g_set_error_literal (error, ST_ERROR, ST_ERROR_INVALID_RESPONSE,
			   "invalid stats payload from peer");
      return FALSE;
    }
  g_variant_unref (stats);
  return TRUE;
}

static gboolean
client_bootstrap_after_connect (STClient * self, GCancellable * cancellable,
				GError ** error)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GError *local_error = NULL;

  priv->proxy =
    st_service_proxy_new_sync (priv->connection, G_DBUS_PROXY_FLAGS_NONE,
			       NULL, ST_SERVICE_DBUS_PATH, cancellable,
			       &local_error);
  if (priv->proxy == NULL)
    {
      g_propagate_error (error, local_error);
      return FALSE;
    }

  g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (priv->proxy),
				    ST_CLIENT_DBUS_TIMEOUT_MS);

  if (!client_authenticate (self, cancellable, &local_error))
    {
      g_propagate_error (error, local_error);
      return FALSE;
    }

  /* Soft-fail: missing name/version must not abort the connect path. */
  client_fetch_service_info (self, cancellable);

  /* Snapshot first, then subscribe, to avoid dropping early signals. */
  if (!client_fetch_snapshot (self, cancellable, &local_error))
    {
      g_propagate_error (error, local_error);
      return FALSE;
    }

  client_subscribe_proxy_signals (self);

  if (priv->connection != NULL)
    priv->connection_closed_sid =
      g_signal_connect (priv->connection, "closed",
			G_CALLBACK (on_connection_closed), self);

  client_set_state (self, ST_CLIENT_STATE_READY);
  client_emit_signal (self, SIGNAL_CONNECTED, ST_CLIENT_STATE_READY, FALSE,
		      FALSE, FALSE, priv->peer_address);
  return TRUE;
}

static void
client_fail_session (STClient * self, const gchar * message, GError * error)
{
  gchar *msg;

  if (message != NULL)
    msg = g_strdup (message);
  else if (error != NULL)
    msg = g_strdup (error->message);
  else
    msg = g_strdup ("connection failed");

  client_teardown_connection (self, FALSE, FALSE);
  client_set_state (self, ST_CLIENT_STATE_FAILED);
  client_emit_signal (self, SIGNAL_CONNECTION_FAILED, ST_CLIENT_STATE_FAILED,
		      FALSE, FALSE, FALSE, msg);
  g_free (msg);
}

gboolean
st_client_start (STClient * self, const gchar * address, guint16 port,
		 GError ** error)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gboolean r = FALSE;
  gchar addr[0x40];
  GError *local_error = NULL;

  g_rec_mutex_lock (&priv->lock);
  if (priv->state == ST_CLIENT_STATE_PENDING
      || priv->state == ST_CLIENT_STATE_READY)
    {
      g_rec_mutex_unlock (&priv->lock);
      g_set_error_literal (error, ST_ERROR, ST_ERROR_SYSTEM,
			   "client start already in progress or completed");
      return FALSE;
    }
  g_rec_mutex_unlock (&priv->lock);

  client_set_state (self, ST_CLIENT_STATE_PENDING);

  snprintf (addr, sizeof addr, "tcp:host=%s,port=%hu", address, port);
  g_free (priv->peer_address);
  priv->peer_address = g_strdup (addr);

  priv->connection =
    g_dbus_connection_new_for_address_sync (addr,
					    G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
					    NULL, NULL, &local_error);

  if (priv->connection == NULL)
    {
      client_fail_session (self, NULL, local_error);
      g_propagate_error (error, local_error);
      return FALSE;
    }

  LOGD ("dbus connection established");

  if (client_bootstrap_after_connect (self, NULL, &local_error))
    r = TRUE;
  else
    {
      client_fail_session (self, NULL, local_error);
      g_propagate_error (error, local_error);
    }

  return r;
}

static void
start_async_fail (GTask * task, GError * error)
{
  STClient *self = g_task_get_source_object (task);
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  client_fail_session (self, NULL, error);
  g_clear_object (&priv->start_cancellable);
  g_task_return_error (task, error);
  g_object_unref (task);
}

static void
on_start_async_connected (GObject * source, GAsyncResult * res,
			  gpointer user_data)
{
  GTask *task = user_data;
  STClient *self = g_task_get_source_object (task);
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GError *error = NULL;

  priv->connection = g_dbus_connection_new_for_address_finish (res, &error);
  if (priv->connection == NULL)
    {
      start_async_fail (task, error);
      return;
    }

  LOGD ("async dbus connection established");

  if (g_task_return_error_if_cancelled (task))
    {
      client_teardown_connection (self, FALSE, FALSE);
      client_set_state (self, ST_CLIENT_STATE_FAILED);
      g_clear_object (&priv->start_cancellable);
      g_clear_object (&priv->connection);
      g_object_unref (task);
      return;
    }

  if (!client_bootstrap_after_connect (self, g_task_get_cancellable (task),
				       &error))
    {
      start_async_fail (task, error);
      return;
    }

  g_clear_object (&priv->start_cancellable);
  g_task_return_boolean (task, TRUE);
  g_object_unref (task);
}

void
st_client_start_async (STClient * self, const gchar * address, guint16 port,
		       GCancellable * cancellable,
		       GAsyncReadyCallback callback, gpointer user_data)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GTask *task;
  gchar addr[0x40];

  g_rec_mutex_lock (&priv->lock);
  if (priv->state == ST_CLIENT_STATE_PENDING
      || priv->state == ST_CLIENT_STATE_READY)
    {
      g_rec_mutex_unlock (&priv->lock);
      task = g_task_new (self, cancellable, callback, user_data);
      g_task_set_source_tag (task, st_client_start_async);
      g_task_return_new_error (task, ST_ERROR, ST_ERROR_SYSTEM,
			       "client start already in progress or completed");
      g_object_unref (task);
      return;
    }
  g_rec_mutex_unlock (&priv->lock);

  client_set_state (self, ST_CLIENT_STATE_PENDING);
  g_clear_object (&priv->start_cancellable);
  if (cancellable != NULL)
    priv->start_cancellable = g_object_ref (cancellable);
  else
    priv->start_cancellable = g_cancellable_new ();

  snprintf (addr, sizeof addr, "tcp:host=%s,port=%hu", address, port);
  g_free (priv->peer_address);
  priv->peer_address = g_strdup (addr);

  task = g_task_new (self, priv->start_cancellable, callback, user_data);
  g_task_set_source_tag (task, st_client_start_async);

  g_dbus_connection_new_for_address (addr,
				     G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
				     NULL,
				     g_task_get_cancellable (task),
				     on_start_async_connected, task);
}

gboolean
st_client_start_finish (STClient * self, GAsyncResult * result,
			GError ** error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);

  return g_task_propagate_boolean (G_TASK (result), error);
}

void
st_client_stop (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  if (priv->start_cancellable != NULL)
    g_cancellable_cancel (priv->start_cancellable);

  client_teardown_connection (self, TRUE, FALSE);
  client_set_state (self, ST_CLIENT_STATE_IDLE);
}

gboolean
st_client_swap (STClient * self, const gchar * address, guint16 port,
		GError ** error)
{
  st_client_stop (self);
  return st_client_start (self, address, port, error);
}

static void
st_client_finalize (GObject * object)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (object);

  priv->disposing = TRUE;

  if (priv->start_cancellable != NULL)
    {
      g_cancellable_cancel (priv->start_cancellable);
      g_clear_object (&priv->start_cancellable);
    }

  client_teardown_connection (ST_CLIENT (object), FALSE, FALSE);

  g_clear_pointer (&priv->auth_token, g_free);
  g_clear_pointer (&priv->peer_address, g_free);
  if (priv->notify_context != NULL)
    g_main_context_unref (priv->notify_context);
  g_ptr_array_unref (priv->inputs);
  g_ptr_array_unref (priv->outputs);
  g_clear_object (&priv->stats);
  g_rec_mutex_clear (&priv->lock);

  G_OBJECT_CLASS (st_client_parent_class)->finalize (object);
}

static void
st_client_class_init (STClientClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->finalize = st_client_finalize;

  st_client_signals[SIGNAL_STATE_CHANGED] =
    g_signal_new ("state-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_UINT);
  st_client_signals[SIGNAL_CONNECTED] =
    g_signal_new ("connected", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_STRING);
  st_client_signals[SIGNAL_DISCONNECTED] =
    g_signal_new ("disconnected", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_BOOLEAN);
  st_client_signals[SIGNAL_CONNECTION_FAILED] =
    g_signal_new ("connection-failed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_STRING);
  st_client_signals[SIGNAL_IO_LIST_CHANGED] =
    g_signal_new ("io-list-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		  G_TYPE_BOOLEAN, G_TYPE_BOOLEAN);
  st_client_signals[SIGNAL_AUTHENTICATED] =
    g_signal_new ("authenticated", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  st_client_signals[SIGNAL_SERVICE_INFO] =
    g_signal_new ("service-info", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 4,
		  G_TYPE_STRING, G_TYPE_INT, G_TYPE_INT, G_TYPE_INT);
  st_client_signals[SIGNAL_INPUT_CHANGED] =
    g_signal_new ("input-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  ST_TYPE_INPUT);
  st_client_signals[SIGNAL_OUTPUT_CHANGED] =
    g_signal_new ("output-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  ST_TYPE_OUTPUT);
  st_client_signals[SIGNAL_STATS_CHANGED] =
    g_signal_new ("stats-changed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  ST_TYPE_STATS);
}

static void
st_client_init (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  g_rec_mutex_init (&priv->lock);
  priv->notify_context = ref_default_notify_context ();
  priv->auth_token = NULL;
  priv->peer_address = NULL;
  priv->service_name = NULL;
  memset (&priv->service_version, 0, sizeof (priv->service_version));
  priv->service_version_valid = FALSE;
  priv->connection = NULL;
  priv->proxy = NULL;
  priv->input_changed_sid = 0;
  priv->output_changed_sid = 0;
  priv->stats_changed_sid = 0;
  priv->io_list_changed_sid = 0;
  priv->connection_closed_sid = 0;
  priv->inputs = g_ptr_array_new_full (0, g_object_unref);
  priv->outputs = g_ptr_array_new_full (0, g_object_unref);
  priv->stats = st_stats_new ("noname");
  priv->state = ST_CLIENT_STATE_IDLE;
  priv->start_cancellable = NULL;
  priv->disposing = FALSE;
}

STClient *
st_client_new (void)
{
  STClient *r = g_object_new (ST_TYPE_CLIENT, NULL);

  LOGD ("Created client %p", r);
  return r;
}

STClientState
st_client_get_state (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  STClientState state;

  g_rec_mutex_lock (&priv->lock);
  state = priv->state;
  g_rec_mutex_unlock (&priv->lock);
  return state;
}

gboolean
st_client_is_ready (STClient * self)
{
  return st_client_get_state (self) == ST_CLIENT_STATE_READY;
}

gboolean
st_client_get_connected (STClient * self)
{
  return st_client_is_ready (self);
}

void
st_client_set_notify_context (STClient * self, GMainContext * ctx)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->notify_context != NULL)
    g_main_context_unref (priv->notify_context);
  priv->notify_context =
    ctx != NULL ? g_main_context_ref (ctx) : ref_default_notify_context ();
  g_rec_mutex_unlock (&priv->lock);

  client_apply_io_notify_context (self);
}

GMainContext *
st_client_get_notify_context (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GMainContext *ctx;

  g_rec_mutex_lock (&priv->lock);
  ctx = priv->notify_context != NULL
    ? g_main_context_ref (priv->notify_context) : NULL;
  g_rec_mutex_unlock (&priv->lock);
  return ctx;
}

void
st_client_set_auth_token (STClient * self, const gchar * token)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  g_free (priv->auth_token);
  if (token == NULL || token[0] == '\0')
    priv->auth_token = NULL;
  else
    priv->auth_token = g_strdup (token);
  g_rec_mutex_unlock (&priv->lock);
}

gchar *
st_client_get_auth_token (const STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE ((STClient *) self);
  gchar *copy = NULL;

  g_rec_mutex_lock (&priv->lock);
  if (priv->auth_token != NULL)
    copy = g_strdup (priv->auth_token);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

const GPtrArray *
st_client_get_inputs (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  return priv->inputs;
}

const GPtrArray *
st_client_get_outputs (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  return priv->outputs;
}

GPtrArray *
st_client_dup_inputs (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GPtrArray *copy;

  g_rec_mutex_lock (&priv->lock);
  copy = g_ptr_array_copy (priv->inputs, copy_st_input, NULL);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

GPtrArray *
st_client_dup_outputs (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  GPtrArray *copy;

  g_rec_mutex_lock (&priv->lock);
  copy = g_ptr_array_copy (priv->outputs, copy_st_output, NULL);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

const STStats *
st_client_get_stats (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);

  return priv->stats;
}

gchar *
st_client_get_service_name (STClient * self)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gchar *name = NULL;
  GError *error = NULL;

  g_rec_mutex_lock (&priv->lock);
  if (priv->service_name != NULL)
    {
      name = g_strdup (priv->service_name);
      g_rec_mutex_unlock (&priv->lock);
      return name;
    }
  g_rec_mutex_unlock (&priv->lock);

  if (priv->proxy == NULL)
    return NULL;

  if (!st_service_call_get_name_sync (priv->proxy, &name, NULL, &error))
    {
      g_clear_error (&error);
      return NULL;
    }

  g_rec_mutex_lock (&priv->lock);
  if (priv->service_name == NULL && name != NULL)
    priv->service_name = g_strdup (name);
  g_rec_mutex_unlock (&priv->lock);

  return name;
}

gboolean
st_client_set_output (STClient * self, const gchar * name, double value,
		      guint64 flags)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gint code = 0;
  GError *error = NULL;

  if (priv->proxy == NULL)
    return FALSE;

  if (!st_service_call_set_output_sync (priv->proxy, name, value, flags,
					&code, NULL, &error))
    {
      LOGE ("error call SetOutput: %s",
	    error ? error->message : "unknown error");
      g_clear_error (&error);
      return FALSE;
    }

  return code != 0;
}

gboolean
st_client_set_input (STClient * self, const gchar * name, double value,
		     guint64 flags)
{
  STClientPrivate *priv = ST_CLIENT_GET_PRIVATE (self);
  gint code = 0;
  GError *error = NULL;

  if (priv->proxy == NULL)
    return FALSE;

  if (!st_service_call_set_input_sync (priv->proxy, name, value, flags,
				       &code, NULL, &error))
    {
      LOGE ("error call SetInput: %s",
	    error ? error->message : "unknown error");
      g_clear_error (&error);
      return FALSE;
    }

  return code != 0;
}
