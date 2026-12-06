/*
 * starter-core - mdns.c
 *
 * mDNS discovery intake: Avahi callbacks only submit peer tasks.
 * Connect/register/remove run on the global task pool (see task-jobs.c).
 *
 * Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include <stdio.h>

#include <gio/gio.h>

#include "internals.h"
#include "task-jobs.h"

#ifdef ENABLE_DEBUG_SERVER
#include "debug-server.h"
#endif

static void
on_mdns_service_removed (STMDNS * mdns, const gchar * name,
			 gpointer user_data)
{
  STCore *self = user_data;

  (void) mdns;

  if (name == NULL || name[0] == '\0')
    return;

  st_core_task_jobs_submit_peer_remove (self, name);
}

static void
on_mdns_service_added (STMDNS * mdns, STMDNSService * service,
		       gpointer user_data)
{
  STCore *self = user_data;
  gchar *name;
  gchar *type;
  gchar *address;
  gint proto;
  guint16 port;

  (void) mdns;

  name = st_mdns_service_dup_name (service);
  type = st_mdns_service_dup_mdns_type (service);
  proto = st_mdns_service_get_proto (service);
  address = g_strdup (st_mdns_service_get_address (service));
  port = st_mdns_service_get_port (service);

  LOGD ("service added: %s type=%s proto=%d", name, type, proto);

  if (g_regex_match_simple (self->srvmatch, name, G_REGEX_OPTIMIZE, 0))
    {
      gboolean known;

      g_rec_mutex_lock (&self->peer_lock);
      known = g_hash_table_contains (self->clients, name)
	|| g_hash_table_contains (self->pending_clients, name);
      g_rec_mutex_unlock (&self->peer_lock);

      if (!known)
	st_core_task_jobs_submit_peer_connect (self, name, address, port);
    }

  g_free (name);
  g_free (type);
  g_free (address);
}

gboolean
st_core_mdns_init (STCore * self)
{
  gboolean r = FALSE;

  self->pending_clients =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
			   st_core_task_jobs_pending_client_free);
  g_rec_mutex_init (&self->peer_lock);

  if (self->engine_context == NULL)
    self->engine_context = g_main_context_ref (g_main_context_default ());

  if (DISCOVERY_ENABLED (self))
    {
      if ((self->mdns = st_mdns_new ()) != NULL)
	{
	  /* Discovery callbacks stay on the engine (intake → submit tasks). */
	  st_mdns_set_notify_context (self->mdns, self->engine_context);

	  g_signal_connect (self->mdns, "service-added",
			    G_CALLBACK (on_mdns_service_added), self);
	  g_signal_connect (self->mdns, "service-removed",
			    G_CALLBACK (on_mdns_service_removed), self);

	  r = TRUE;
	}
    }
  else
    r = TRUE;

  return r;
}

void
st_core_mdns_finish (STCore * self)
{
  if (self->pending_clients)
    g_hash_table_remove_all (self->pending_clients);

  if (DISCOVERY_ENABLED (self) && self->mdns)
    {
      g_object_unref (G_OBJECT (self->mdns));
      self->mdns = NULL;
    }

  g_rec_mutex_clear (&self->peer_lock);
  g_clear_pointer (&self->engine_context, g_main_context_unref);
}
