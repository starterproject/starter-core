/*
 * libstarter-core - service-dbus.h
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

#ifndef STARTER_SERVICE_DBUS_H_INCLUDED
#define STARTER_SERVICE_DBUS_H_INCLUDED

#include <gio/gio.h>

G_BEGIN_DECLS
#define ST_SERVICE_DBUS_PATH "/org/starter/service"
#define ST_SERVICE_DBUS_INTERFACE "org.starter.Service"
/*
 * Short peer description for logs / STServerPeer.info (credentials or tcp:…).
 * Transfer full; never NULL.
 */
  gchar * st_peer_connection_info (GDBusConnection * connection);

G_END_DECLS
#endif /* STARTER_SERVICE_DBUS_H_INCLUDED */
