/*
 * libstarter-core - mdns.c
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

#include <avahi-client/client.h>
#include <avahi-client/lookup.h>
#include <avahi-client/publish.h>
#include <avahi-common/error.h>
#include <avahi-common/address.h>
#include <avahi-common/domain.h>

#include <avahi-glib/glib-malloc.h>
#include <avahi-glib/glib-watch.h>

#include <glib.h>

#include <starter/mdns.h>

#include "internals.h"

struct _STMDNS
{
  GObject parent_instance;
  gint options;
  AvahiGLibPoll *poll;
  AvahiClient *client;
  AvahiEntryGroup *group;
  /* Previous committed groups (kept alive until finalize). */
  GPtrArray *committed_groups;
  AvahiServiceTypeBrowser *service_type_browser;
  GHashTable *service_browsers;
  GList *services;
  GMainContext *notify_context;
  gboolean disposing;
  gboolean reconnect_pending;
};

enum
{
  ST_MDNS_SIGNAL_SERVICE_ADDED,
  ST_MDNS_SIGNAL_SERVICE_REMOVED,
  ST_MDNS_SIGNAL_COUNT
};

static gint st_mdns_signals[ST_MDNS_SIGNAL_COUNT];

typedef struct
{
  STMDNS *self;
  guint signal_id;
  STMDNSService *service;
  gchar *name;
} MdnsEmitJob;

static GMainContext *
mdns_ref_default_notify_context (void)
{
  GMainContext *ctx = g_main_context_ref_thread_default ();

  if (ctx == NULL)
    ctx = g_main_context_ref (g_main_context_default ());
  return ctx;
}

static GMainContext *
mdns_notify_context (STMDNS * self)
{
  return self->notify_context != NULL
    ? self->notify_context : g_main_context_default ();
}

static gboolean
mdns_emit_idle (gpointer user_data)
{
  MdnsEmitJob *job = user_data;

  if (job->signal_id == ST_MDNS_SIGNAL_SERVICE_ADDED)
    g_signal_emit (job->self, st_mdns_signals[ST_MDNS_SIGNAL_SERVICE_ADDED],
		   0, job->service);
  else if (job->signal_id == ST_MDNS_SIGNAL_SERVICE_REMOVED)
    g_signal_emit (job->self, st_mdns_signals[ST_MDNS_SIGNAL_SERVICE_REMOVED],
		   0, job->name != NULL ? job->name : "");

  g_object_unref (job->self);
  g_clear_object (&job->service);
  g_free (job->name);
  g_free (job);
  return G_SOURCE_REMOVE;
}

static void
mdns_emit_hook (STMDNS * self, guint signal_id, STMDNSService * service,
		const gchar * name)
{
  GMainContext *ctx;

  if (self->disposing)
    return;

  ctx = mdns_notify_context (self);
  if (g_main_context_is_owner (ctx))
    {
      if (signal_id == ST_MDNS_SIGNAL_SERVICE_ADDED)
	g_signal_emit (self, st_mdns_signals[ST_MDNS_SIGNAL_SERVICE_ADDED], 0,
		       service);
      else
	g_signal_emit (self, st_mdns_signals[ST_MDNS_SIGNAL_SERVICE_REMOVED],
		       0, name != NULL ? name : "");
      return;
    }

  {
    MdnsEmitJob *job = g_new0 (MdnsEmitJob, 1);

    job->self = g_object_ref (self);
    job->signal_id = signal_id;
    job->service = service != NULL ? g_object_ref (service) : NULL;
    job->name = name != NULL ? g_strdup (name) : NULL;
    g_main_context_invoke (ctx, mdns_emit_idle, job);
  }
}

static void
avahi_service_browser_destroy (gpointer p)
{
  avahi_service_browser_free (p);
}

static const STMDNSService *
lookup_service (STMDNS * self, const gchar * name, const gchar * type,
		const gchar * host, const gchar * address, guint16 port,
		int proto, int iface)
{
  GList *node;
  STMDNSService *b;
  STMDNSService *r = NULL;

  b = st_mdns_service_new (name, type, host, address, port, proto, iface);

  node =
    g_list_find_custom (self->services, b,
			(GCompareFunc) st_mdns_service_compare);

  if (node)
    r = node->data;

  g_object_unref (b);

  return r;
}

static guint
count_services_by_name_and_type (STMDNS * self, const gchar * name,
				 const gchar * type)
{
  guint n = 0;
  GList *node;

  for (node = self->services; node; node = node->next)
    {
      STMDNSService *service = node->data;

      if (g_strcmp0 (name, st_mdns_service_get_name (service)) == 0
	  && g_strcmp0 (type, st_mdns_service_get_mdns_type (service)) == 0)
	n++;
    }

  return n;
}

/* Remove only the instance for this Avahi interface (+ AF proto). */
static guint
remove_service_instance (STMDNS * self, const gchar * name,
			 const gchar * type, gint iface, gint proto)
{
  guint removed = 0;
  gboolean done = FALSE;

  while (!done)
    {
      GList *node;
      gboolean found = FALSE;

      for (node = self->services; node; node = node->next)
	{
	  STMDNSService *service = node->data;

	  if (g_strcmp0 (name, st_mdns_service_get_name (service)) == 0
	      && g_strcmp0 (type,
			    st_mdns_service_get_mdns_type (service)) == 0
	      && st_mdns_service_get_iface (service) == iface
	      && st_mdns_service_get_proto (service) == proto)
	    {
	      self->services = g_list_remove (self->services, service);
	      g_object_unref (service);
	      removed++;
	      found = TRUE;
	      break;
	    }
	}

      if (!found)
	done = TRUE;
    }

  return removed;
}

static void
entry_group_callback (AvahiEntryGroup * g, AvahiEntryGroupState state,
		      AVAHI_GCC_UNUSED void *userdata)
{
  STMDNS *self = userdata;

  switch (state)
    {
    case AVAHI_ENTRY_GROUP_ESTABLISHED:
      LOGD ("Group successfully established.");
      break;
    case AVAHI_ENTRY_GROUP_COLLISION:
      {
	LOGE ("Service name collision");
	break;
      }
    case AVAHI_ENTRY_GROUP_FAILURE:
      LOGE ("Entry group failure: %s",
	    avahi_strerror (avahi_client_errno
			    (avahi_entry_group_get_client (g))));
      break;
    case AVAHI_ENTRY_GROUP_UNCOMMITED:
    case AVAHI_ENTRY_GROUP_REGISTERING:
      ;
    }
}

static void
resolve_cb (AvahiServiceResolver * r, AvahiIfIndex interface,
	    AvahiProtocol protocol, AvahiResolverEvent event,
	    const char *name, const char *type, const char *domain,
	    const char *host_name, const AvahiAddress * address,
	    uint16_t port, AvahiStringList * txt,
	    AvahiLookupResultFlags flags, gpointer userdata)
{

  STMDNS *self = userdata;

  avahi_service_resolver_free (r);

  if (event == AVAHI_RESOLVER_FOUND)
    {
      char addr_str[AVAHI_ADDRESS_STR_MAX];

      LOGD ("new service resolved: %s", name);

      avahi_address_snprint (addr_str, sizeof (addr_str), address);

      if (self->services == NULL
	  || lookup_service (self, name, type, host_name, addr_str, port,
			     avahi_proto_to_af (protocol), interface) == NULL)
	{
	  STMDNSService *p;

	  LOGD ("service not found in list, add");

	  p =
	    st_mdns_service_new (name, type, host_name, addr_str, port,
				 avahi_proto_to_af (protocol), interface);

	  self->services = g_list_append (self->services, p);

	  mdns_emit_hook (self, ST_MDNS_SIGNAL_SERVICE_ADDED, p, NULL);

	  LOGI ("new service: %s %s:%hu", name, addr_str, port);
	  LOGD
	    ("new service detail: name=%s type=%s host=%s address=%s port=%hu proto=%d iface=%d",
	     name, type, host_name, addr_str, port, protocol, interface);
	}
      else
	LOGD ("service already in list");

    }
  else if (event == AVAHI_RESOLVER_FAILURE)
    {
      LOGE ("Resolver failed for %s: %s", name,
	    avahi_strerror (avahi_client_errno (self->client)));
    }
}

static void
service_browser_cb (AvahiServiceBrowser * b,
		    AvahiIfIndex interface,
		    AvahiProtocol protocol,
		    AvahiBrowserEvent event,
		    const char *name,
		    const char *type,
		    const char *domain,
		    AvahiLookupResultFlags flags, gpointer userdata)
{

  STMDNS *self = userdata;

  if (event == AVAHI_BROWSER_NEW)
    {
      LOGD ("Found new service instance: %s (%s) on domain %s", name, type,
	    domain);

      if (avahi_service_resolver_new
	  (self->client, interface, protocol, name, type, domain,
	   AVAHI_PROTO_UNSPEC, 0, resolve_cb, self) != NULL)
	{
	  LOGD ("service resolver created successfully");
	}
      else
	{
	  LOGE ("Failed to create resolver for %s: %s", name,
		avahi_strerror (avahi_client_errno (self->client)));
	}
    }
  else if (event == AVAHI_BROWSER_REMOVE)
    {
      guint remaining;
      guint removed;

      LOGD ("Service instance removed: %s (iface=%d proto=%d)", name,
	    interface, protocol);

      removed =
	remove_service_instance (self, name, type, interface,
				 avahi_proto_to_af (protocol));
      remaining = count_services_by_name_and_type (self, name, type);

      /* Only drop the peer when no interface still advertises it. */
      if (remaining == 0)
	{
	  LOGI ("service removed: %s", name);
	  LOGD ("last instance of %s gone, emit service-removed", name);
	  mdns_emit_hook (self, ST_MDNS_SIGNAL_SERVICE_REMOVED, NULL, name);
	}
      else
	LOGD ("service %s still present on %u other instance(s)", name,
	      remaining);
    }
  else if (event == AVAHI_BROWSER_ALL_FOR_NOW)
    {
      LOGD ("--- Finished listing current services for %s ---", type);
    }
  else if (event == AVAHI_BROWSER_FAILURE)
    {
      LOGE ("Browser failure: %s",
	    avahi_strerror (avahi_client_errno
			    (avahi_service_browser_get_client (b))));
    }
}

static void
service_type_browser_cb (AvahiServiceTypeBrowser * b,
			 AvahiIfIndex interface,
			 AvahiProtocol protocol,
			 AvahiBrowserEvent event,
			 const char *type,
			 const char *domain,
			 AvahiLookupResultFlags flags, void *userdata)
{

  STMDNS *self = userdata;

  switch (event)
    {

    case AVAHI_BROWSER_NEW:
      LOGD ("found new service type: %s on domain %s", type, domain);

      /* Avahi can report an empty or otherwise unusable type; skip it. */
      if (type == NULL || !avahi_is_valid_service_type_generic (type))
	{
	  LOGD ("ignore invalid service type");
	  break;
	}

      if (g_hash_table_lookup (self->service_browsers, type) == NULL)
	{
	  AvahiServiceBrowser *browser;

	  LOGD ("service type not found, create browser");

	  if ((browser =
	       avahi_service_browser_new (self->client, AVAHI_IF_UNSPEC,
					  AVAHI_PROTO_UNSPEC, type, domain, 0,
					  service_browser_cb, self)) != NULL)
	    {
	      g_hash_table_insert (self->service_browsers, g_strdup (type),
				   browser);

	      LOGD ("service browser created successfully");
	    }
	  else
	    {
	      LOGW ("error create service browser for %s: %s", type,
		    avahi_strerror (avahi_client_errno (self->client)));
	    }
	}
      else
	LOGD ("service type already found, skip");
      break;
    case AVAHI_BROWSER_REMOVE:
      LOGD ("service type: %s removed from domain %s", type, domain);
      break;
    case AVAHI_BROWSER_FAILURE:
      LOGW ("service type browser failed: %s",
	    avahi_strerror (avahi_client_errno (self->client)));
      break;
    case AVAHI_BROWSER_CACHE_EXHAUSTED:
      break;
    case AVAHI_BROWSER_ALL_FOR_NOW:
      break;
    }
}

static void client_state_cb (AvahiClient * c, AvahiClientState state,
			     gpointer userdata);
static void mdns_schedule_reconnect (STMDNS * self);

static void
mdns_teardown_avahi_objects (STMDNS * self)
{
  if (self->service_browsers != NULL)
    g_hash_table_remove_all (self->service_browsers);

  if (self->service_type_browser != NULL)
    {
      avahi_service_type_browser_free (self->service_type_browser);
      self->service_type_browser = NULL;
    }

  g_clear_pointer (&self->committed_groups, g_ptr_array_unref);

  if (self->group != NULL)
    {
      avahi_entry_group_free (self->group);
      self->group = NULL;
    }

  if (self->client != NULL)
    {
      avahi_client_free (self->client);
      self->client = NULL;
    }
}

static gboolean
mdns_reconnect_idle (gpointer user_data)
{
  STMDNS *self = user_data;
  int error = 0;

  self->reconnect_pending = FALSE;
  if (self->disposing || self->poll == NULL)
    {
      g_object_unref (self);
      return G_SOURCE_REMOVE;
    }

  mdns_teardown_avahi_objects (self);

  self->client =
    avahi_client_new (avahi_glib_poll_get (self->poll), 0, client_state_cb,
		      self, &error);
  if (self->client == NULL)
    {
      /* Degraded: Avahi may be down; keep retrying without abort. */
      LOGW ("avahi client reconnect failed: %s", avahi_strerror (error));
      mdns_schedule_reconnect (self);
    }
  else
    LOGD ("avahi client recreated after failure");

  g_object_unref (self);
  return G_SOURCE_REMOVE;
}

static void
mdns_schedule_reconnect (STMDNS * self)
{
  if (self->disposing || self->reconnect_pending)
    return;

  self->reconnect_pending = TRUE;
  g_timeout_add_seconds (2, mdns_reconnect_idle, g_object_ref (self));
}

static void
client_state_cb (AvahiClient * c, AvahiClientState state, gpointer userdata)
{
  STMDNS *self = userdata;

  switch (state)
    {
    case AVAHI_CLIENT_S_RUNNING:
      {
	LOGD ("avahi client running");

	if ((self->options & ST_MDNS_OPTION_NO_DISCOVERY) == 0)
	  {
	    if (self->service_type_browser == NULL
		&& (self->service_type_browser =
		    avahi_service_type_browser_new (c, AVAHI_IF_UNSPEC,
						    AVAHI_PROTO_UNSPEC, "", 0,
						    service_type_browser_cb,
						    self)) != NULL)
	      {
		LOGD ("service type browser created successfully");
	      }
	    else if (self->service_type_browser == NULL)
	      {
		LOGE ("error create avahi service browser");
	      }
	  }
	else
	  LOGD
	    ("got option ST_MDNS_OPTION_NO_DISCOVERY. do not create service_type_browser");

	if (self->group == NULL
	    && (self->group =
		avahi_entry_group_new (c, entry_group_callback,
				       self)) != NULL)
	  {
	    LOGD ("group created successfully");
	  }
	else if (self->group == NULL)
	  {
	    LOGE ("error create avahi group");
	  }
      }
      break;
    case AVAHI_CLIENT_FAILURE:
      LOGW ("avahi client failure: %s",
	    avahi_strerror (avahi_client_errno (c)));
      /* Soft retry: recreate client; discovery resumes when Avahi is back. */
      mdns_schedule_reconnect (self);
      break;
    default:
      LOGW ("unmanaged state %d", state);
      break;
    }
}


G_DEFINE_TYPE (STMDNS, st_mdns, G_TYPE_OBJECT)
     static void st_mdns_dispose (GObject * gobject)
{
  STMDNS *self = ST_MDNS (gobject);

  self->disposing = TRUE;
  G_OBJECT_CLASS (st_mdns_parent_class)->dispose (gobject);
}

static void
st_mdns_finalize (GObject * gobject)
{
  STMDNS *self = ST_MDNS (gobject);

  LOGD ("finalize STMDNS %p", gobject);

  self->disposing = TRUE;
  mdns_teardown_avahi_objects (self);

  if (self->service_browsers != NULL)
    {
      g_hash_table_unref (self->service_browsers);
      self->service_browsers = NULL;
    }

  g_list_free_full (self->services, g_object_unref);
  self->services = NULL;

  if (self->poll != NULL)
    {
      avahi_glib_poll_free (self->poll);
      self->poll = NULL;
    }

  if (self->notify_context != NULL)
    g_main_context_unref (self->notify_context);

  G_OBJECT_CLASS (st_mdns_parent_class)->finalize (gobject);
}

static void
st_mdns_class_init (STMDNSClass * klass)
{
  GObjectClass *self_class = G_OBJECT_CLASS (klass);

  st_mdns_signals[ST_MDNS_SIGNAL_SERVICE_ADDED] =
    g_signal_new ("service-added", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  ST_TYPE_MDNS_SERVICE);

  st_mdns_signals[ST_MDNS_SIGNAL_SERVICE_REMOVED] =
    g_signal_new ("service-removed", G_TYPE_FROM_CLASS (klass),
		  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		  G_TYPE_STRING);

  self_class->dispose = st_mdns_dispose;
  self_class->finalize = st_mdns_finalize;
}

static void
st_mdns_init (STMDNS * self)
{
  self->options = 0;
  self->poll = 0;
  self->client = NULL;
  self->group = NULL;
  self->committed_groups = NULL;
  self->service_type_browser = NULL;
  self->service_browsers =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
			   (GDestroyNotify) avahi_service_browser_destroy);
  self->services = NULL;
  self->notify_context = mdns_ref_default_notify_context ();
  self->disposing = FALSE;
  self->reconnect_pending = FALSE;
}

STMDNS *
st_mdns_new_with_options (int options)
{
  STMDNS *r;

  r = g_object_new (ST_TYPE_MDNS, NULL);

  r->options = options;

  if ((r->poll = avahi_glib_poll_new (NULL, G_PRIORITY_DEFAULT)) != NULL)
    {
      int error;

      if ((r->client =
	   avahi_client_new (avahi_glib_poll_get (r->poll), 0,
			     client_state_cb, r, &error)) != NULL)
	{
	  LOGD ("avahi client created successfully");
	}
      else
	{
	  /* Soft: object stays usable; reconnect when daemon returns. */
	  LOGW ("error creating avahi client: %s", avahi_strerror (error));
	  mdns_schedule_reconnect (r);
	}
    }
  else
    LOGW ("error allocate glib poll");

  return r;
}

STMDNS *
st_mdns_new (void)
{
  return st_mdns_new_with_options (0);
}

void
st_mdns_set_notify_context (STMDNS * self, GMainContext * ctx)
{
  g_return_if_fail (ST_IS_MDNS (self));

  if (self->notify_context != NULL)
    g_main_context_unref (self->notify_context);
  self->notify_context =
    ctx !=
    NULL ? g_main_context_ref (ctx) : mdns_ref_default_notify_context ();
}

const GList *
st_mdns_get_all_services (STMDNS * self)
{
  return self->services;
}

static gboolean
mdns_ensure_writable_group (STMDNS * self)
{
  AvahiEntryGroupState state;

  if (self == NULL || self->client == NULL)
    return FALSE;

  if (self->group == NULL)
    {
      self->group =
	avahi_entry_group_new (self->client, entry_group_callback, self);
      return self->group != NULL;
    }

  state = avahi_entry_group_get_state (self->group);
  if (state == AVAHI_ENTRY_GROUP_UNCOMMITED)
    return TRUE;

  /* Already committed (or registering): open a fresh group for more services. */
  if (self->committed_groups == NULL)
    self->committed_groups =
      g_ptr_array_new_with_free_func ((GDestroyNotify)
				      avahi_entry_group_free);

  g_ptr_array_add (self->committed_groups, self->group);
  self->group =
    avahi_entry_group_new (self->client, entry_group_callback, self);
  return self->group != NULL;
}

gboolean
st_mdns_add_service (STMDNS * self, const gchar * name, const gchar * type,
		     guint16 port)
{
  g_return_val_if_fail (self != NULL, FALSE);
  g_return_val_if_fail (name != NULL && *name != '\0', FALSE);
  g_return_val_if_fail (type != NULL && *type != '\0', FALSE);

  if (!mdns_ensure_writable_group (self))
    return FALSE;

  if (avahi_entry_group_add_service
      (self->group, AVAHI_IF_UNSPEC, AVAHI_PROTO_UNSPEC, 0, name, type, NULL,
       NULL, port, NULL) < 0)
    {
      LOGE ("avahi_entry_group_add_service(%s): %s", name,
	    avahi_strerror (avahi_client_errno (self->client)));
      return FALSE;
    }

  return TRUE;
}

gboolean
st_mdns_commit (STMDNS * self)
{
  g_return_val_if_fail (self != NULL, FALSE);

  if (self->group == NULL)
    return FALSE;

  if (avahi_entry_group_is_empty (self->group))
    return TRUE;

  if (avahi_entry_group_commit (self->group) < 0)
    {
      LOGE ("avahi_entry_group_commit: %s",
	    avahi_strerror (avahi_client_errno (self->client)));
      return FALSE;
    }

  return TRUE;
}

gboolean
st_mdns_publish_service (STMDNS * self, const gchar * name,
			 const gchar * type, guint16 port)
{
  if (!st_mdns_add_service (self, name, type, port))
    return FALSE;
  return st_mdns_commit (self);
}
