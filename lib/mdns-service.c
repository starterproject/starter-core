/*
 * libstarter-core - mdns-service.c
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

#include <string.h>

#include <glib.h>

#include <starter/mdns-service.h>

#include "internals.h"

struct _STMDNSService
{
  GObject parent_object;
};

enum
{
  PROP_0,
  PROP_NAME,
  PROP_MDNS_TYPE,
  PROP_HOST,
  PROP_ADDRESS,
  PROP_PORT,
  PROP_PROTO,
  PROP_IFACE,
  N_PROPERTIES
};

enum
{
  PENDING_NAME = 1 << 0,
  PENDING_MDNS_TYPE = 1 << 1,
  PENDING_HOST = 1 << 2,
  PENDING_ADDRESS = 1 << 3,
  PENDING_PORT = 1 << 4,
  PENDING_PROTO = 1 << 5,
  PENDING_IFACE = 1 << 6
};

static GParamSpec *st_mdns_service_properties[N_PROPERTIES];

typedef struct
{
  GRecMutex lock;
  GMainContext *notify_context;
  guint notify_source;
  guint pending;
  gchar *name;
  gchar *type;
  gchar *host;
  gchar *address;
  guint16 port;
  gint proto;
  gint iface;
} STMDNSServicePrivate;

G_DEFINE_TYPE_WITH_PRIVATE (STMDNSService, st_mdns_service, G_TYPE_OBJECT)
#define ST_MDNS_SERVICE_GET_PRIVATE(obj) \
  ((STMDNSServicePrivate *) st_mdns_service_get_instance_private (ST_MDNS_SERVICE (obj)))
     static GMainContext *ref_default_notify_context (void)
{
  GMainContext *ctx = g_main_context_ref_thread_default ();

  if (ctx == NULL)
    ctx = g_main_context_ref (g_main_context_default ());
  return ctx;
}

static gboolean
on_affinity_context (STMDNSServicePrivate * priv)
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
emit_pending_unlocked (STMDNSService * self)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);
  guint pending = priv->pending;

  priv->pending = 0;
  if (pending == 0)
    return;

  g_object_freeze_notify (G_OBJECT (self));
  if (pending & PENDING_NAME)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_NAME]);
  if (pending & PENDING_MDNS_TYPE)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_MDNS_TYPE]);
  if (pending & PENDING_HOST)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_HOST]);
  if (pending & PENDING_ADDRESS)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_ADDRESS]);
  if (pending & PENDING_PORT)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_PORT]);
  if (pending & PENDING_PROTO)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_PROTO]);
  if (pending & PENDING_IFACE)
    g_object_notify_by_pspec (G_OBJECT (self),
			      st_mdns_service_properties[PROP_IFACE]);
  g_object_thaw_notify (G_OBJECT (self));
}

static gboolean
emit_pending_idle (gpointer data)
{
  STMDNSService *self = ST_MDNS_SERVICE (data);
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  priv->notify_source = 0;
  emit_pending_unlocked (self);
  g_rec_mutex_unlock (&priv->lock);
  return G_SOURCE_REMOVE;
}

static void
queue_notify_locked (STMDNSService * self)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);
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
st_mdns_service_set_property (GObject * object, guint prop_id,
			      const GValue * value, GParamSpec * pspec)
{
  STMDNSService *self = ST_MDNS_SERVICE (object);

  switch (prop_id)
    {
    case PROP_NAME:
      st_mdns_service_set_name (self, g_value_get_string (value));
      break;
    case PROP_MDNS_TYPE:
      st_mdns_service_set_mdns_type (self, g_value_get_string (value));
      break;
    case PROP_HOST:
      st_mdns_service_set_host (self, g_value_get_string (value));
      break;
    case PROP_ADDRESS:
      st_mdns_service_set_address (self, g_value_get_string (value));
      break;
    case PROP_PORT:
      st_mdns_service_set_port (self, (guint16) g_value_get_uint (value));
      break;
    case PROP_PROTO:
      st_mdns_service_set_proto (self, g_value_get_int (value));
      break;
    case PROP_IFACE:
      st_mdns_service_set_iface (self, g_value_get_int (value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
st_mdns_service_get_property (GObject * object, guint prop_id, GValue * value,
			      GParamSpec * pspec)
{
  STMDNSService *self = ST_MDNS_SERVICE (object);

  switch (prop_id)
    {
    case PROP_NAME:
      g_value_set_string (value, st_mdns_service_get_name (self));
      break;
    case PROP_MDNS_TYPE:
      g_value_set_string (value, st_mdns_service_get_mdns_type (self));
      break;
    case PROP_HOST:
      g_value_set_string (value, st_mdns_service_get_host (self));
      break;
    case PROP_ADDRESS:
      g_value_set_string (value, st_mdns_service_get_address (self));
      break;
    case PROP_PORT:
      g_value_set_uint (value, st_mdns_service_get_port (self));
      break;
    case PROP_PROTO:
      g_value_set_int (value, st_mdns_service_get_proto (self));
      break;
    case PROP_IFACE:
      g_value_set_int (value, st_mdns_service_get_iface (self));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
st_mdns_service_finalize (GObject * object)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (object);

  LOGD ("finalize STMDNSService %p", object);

  if (priv->notify_source != 0 && priv->notify_context != NULL)
    {
      GSource *src = g_main_context_find_source_by_id (priv->notify_context,
						       priv->notify_source);
      if (src != NULL)
	g_source_destroy (src);
      priv->notify_source = 0;
    }
  if (priv->notify_context != NULL)
    g_main_context_unref (priv->notify_context);

  g_free (priv->name);
  g_free (priv->type);
  g_free (priv->host);
  g_free (priv->address);
  g_rec_mutex_clear (&priv->lock);

  G_OBJECT_CLASS (st_mdns_service_parent_class)->finalize (object);
}

static void
st_mdns_service_class_init (STMDNSServiceClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->finalize = st_mdns_service_finalize;
  gobject_class->set_property = st_mdns_service_set_property;
  gobject_class->get_property = st_mdns_service_get_property;

  st_mdns_service_properties[PROP_NAME] =
    g_param_spec_string ("name", "Name", "DNS-SD service name", NULL,
			 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
			 G_PARAM_EXPLICIT_NOTIFY);
  st_mdns_service_properties[PROP_MDNS_TYPE] =
    g_param_spec_string ("mdns-type", "Type", "DNS-SD service type", NULL,
			 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
			 G_PARAM_EXPLICIT_NOTIFY);
  st_mdns_service_properties[PROP_HOST] =
    g_param_spec_string ("host", "Host", "Resolved host name", NULL,
			 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
			 G_PARAM_EXPLICIT_NOTIFY);
  st_mdns_service_properties[PROP_ADDRESS] =
    g_param_spec_string ("address", "Address", "Resolved address", NULL,
			 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
			 G_PARAM_EXPLICIT_NOTIFY);
  st_mdns_service_properties[PROP_PORT] =
    g_param_spec_uint ("port", "Port", "Service port", 0, G_MAXUINT16, 0,
		       G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		       G_PARAM_EXPLICIT_NOTIFY);
  st_mdns_service_properties[PROP_PROTO] =
    g_param_spec_int ("proto", "Proto", "Address family / Avahi proto",
		      G_MININT, G_MAXINT, 0,
		      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		      G_PARAM_EXPLICIT_NOTIFY);
  st_mdns_service_properties[PROP_IFACE] =
    g_param_spec_int ("iface", "Iface", "Network interface index", G_MININT,
		      G_MAXINT, 0,
		      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		      G_PARAM_EXPLICIT_NOTIFY);

  g_object_class_install_properties (gobject_class, N_PROPERTIES,
				     st_mdns_service_properties);
}

static void
st_mdns_service_init (STMDNSService * self)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_init (&priv->lock);
  priv->notify_context = ref_default_notify_context ();
  priv->notify_source = 0;
  priv->pending = 0;
}

STMDNSService *
st_mdns_service_new (const gchar * name, const gchar * type,
		     const gchar * host, const gchar * address,
		     const guint16 port, const gint proto, const gint iface)
{
  STMDNSService *r;
  STMDNSServicePrivate *priv;

  r = g_object_new (ST_TYPE_MDNS_SERVICE, NULL);
  priv = ST_MDNS_SERVICE_GET_PRIVATE (r);

  g_rec_mutex_lock (&priv->lock);
  priv->name = g_strdup (name);
  priv->type = g_strdup (type);
  priv->host = g_strdup (host);
  priv->address = g_strdup (address);
  priv->port = port;
  priv->proto = proto;
  priv->iface = iface;
  g_rec_mutex_unlock (&priv->lock);

  return r;
}

void
st_mdns_service_set_notify_context (STMDNSService * self,
				    GMainContext * context)
{
  STMDNSServicePrivate *priv;

  g_return_if_fail (ST_IS_MDNS_SERVICE (self));
  priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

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

gint
st_mdns_service_compare (const STMDNSService * self,
			 const STMDNSService * other)
{
  const STMDNSServicePrivate *a;
  const STMDNSServicePrivate *b;
  gint r;

  a = ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self);
  b = ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) other);

  if ((r = g_strcmp0 (a->name, b->name)) != 0)
    return r;
  if ((r = g_strcmp0 (a->type, b->type)) != 0)
    return r;
  if ((r = g_strcmp0 (a->host, b->host)) != 0)
    return r;
  if ((r = g_strcmp0 (a->address, b->address)) != 0)
    return r;
  if (a->port != b->port)
    return a->port < b->port ? -1 : 1;
  if (a->proto != b->proto)
    return a->proto < b->proto ? -1 : 1;
  if (a->iface != b->iface)
    return a->iface < b->iface ? -1 : 1;
  return 0;
}

const gchar *
st_mdns_service_get_name (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->name;
}

gchar *
st_mdns_service_dup_name (const STMDNSService * self)
{
  STMDNSServicePrivate *priv =
    ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self);
  gchar *copy;

  g_rec_mutex_lock (&priv->lock);
  copy = g_strdup (priv->name);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

void
st_mdns_service_set_name (STMDNSService * self, const gchar * name)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (g_strcmp0 (priv->name, name) == 0)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  g_free (priv->name);
  priv->name = g_strdup (name);
  priv->pending |= PENDING_NAME;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

const gchar *
st_mdns_service_get_mdns_type (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->type;
}

gchar *
st_mdns_service_dup_mdns_type (const STMDNSService * self)
{
  STMDNSServicePrivate *priv =
    ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self);
  gchar *copy;

  g_rec_mutex_lock (&priv->lock);
  copy = g_strdup (priv->type);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

void
st_mdns_service_set_mdns_type (STMDNSService * self, const gchar * type)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (g_strcmp0 (priv->type, type) == 0)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  g_free (priv->type);
  priv->type = g_strdup (type);
  priv->pending |= PENDING_MDNS_TYPE;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

const gchar *
st_mdns_service_get_host (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->host;
}

gchar *
st_mdns_service_dup_host (const STMDNSService * self)
{
  STMDNSServicePrivate *priv =
    ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self);
  gchar *copy;

  g_rec_mutex_lock (&priv->lock);
  copy = g_strdup (priv->host);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

void
st_mdns_service_set_host (STMDNSService * self, const gchar * host)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (g_strcmp0 (priv->host, host) == 0)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  g_free (priv->host);
  priv->host = g_strdup (host);
  priv->pending |= PENDING_HOST;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

const gchar *
st_mdns_service_get_address (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->address;
}

gchar *
st_mdns_service_dup_address (const STMDNSService * self)
{
  STMDNSServicePrivate *priv =
    ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self);
  gchar *copy;

  g_rec_mutex_lock (&priv->lock);
  copy = g_strdup (priv->address);
  g_rec_mutex_unlock (&priv->lock);
  return copy;
}

void
st_mdns_service_set_address (STMDNSService * self, const gchar * address)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (g_strcmp0 (priv->address, address) == 0)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  g_free (priv->address);
  priv->address = g_strdup (address);
  priv->pending |= PENDING_ADDRESS;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

guint16
st_mdns_service_get_port (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->port;
}

void
st_mdns_service_set_port (STMDNSService * self, guint16 port)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->port == port)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  priv->port = port;
  priv->pending |= PENDING_PORT;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

gint
st_mdns_service_get_proto (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->proto;
}

void
st_mdns_service_set_proto (STMDNSService * self, gint proto)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->proto == proto)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  priv->proto = proto;
  priv->pending |= PENDING_PROTO;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}

gint
st_mdns_service_get_iface (const STMDNSService * self)
{
  return ST_MDNS_SERVICE_GET_PRIVATE ((STMDNSService *) self)->iface;
}

void
st_mdns_service_set_iface (STMDNSService * self, gint iface)
{
  STMDNSServicePrivate *priv = ST_MDNS_SERVICE_GET_PRIVATE (self);

  g_rec_mutex_lock (&priv->lock);
  if (priv->iface == iface)
    {
      g_rec_mutex_unlock (&priv->lock);
      return;
    }
  priv->iface = iface;
  priv->pending |= PENDING_IFACE;
  queue_notify_locked (self);
  g_rec_mutex_unlock (&priv->lock);
}
