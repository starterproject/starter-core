#
# libstarter-core - Makefile.am
#
# Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 3 of the License, or (at your option) any later version.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU Lesser General Public License for more details.
#
# You should have received a copy of the GNU Lesser General Public
# License along with this library; if not, see <https://www.gnu.org/licenses/>.

lib_LTLIBRARIES = libstarter-core.la

SERVICE_DBUS_XML = $(top_srcdir)/data/dbus/org.starter.Service.xml
DEBUG_DBUS_XML = $(top_srcdir)/data/dbus/org.starter.Core.Debug.xml
ST_DBUS_GEN_DIR = generated
ST_DBUS_GEN_BASE = $(ST_DBUS_GEN_DIR)/starter-service-generated
ST_DBUS_GEN_FILES = $(ST_DBUS_GEN_BASE).c $(ST_DBUS_GEN_BASE).h

BUILT_SOURCES = $(ST_DBUS_GEN_FILES)
nodist_libstarter_core_la_SOURCES = $(ST_DBUS_GEN_BASE).c

$(ST_DBUS_GEN_DIR):
	$(MKDIR_P) $(ST_DBUS_GEN_DIR)

$(ST_DBUS_GEN_BASE).c $(ST_DBUS_GEN_BASE).h: $(SERVICE_DBUS_XML) | $(ST_DBUS_GEN_DIR)
	$(AM_V_GEN)$(GDBUS_CODEGEN) \
	  --interface-prefix org.starter. \
	  --c-namespace St \
	  --generate-c-code $(ST_DBUS_GEN_BASE) \
	  --pragma-once \
	  $(SERVICE_DBUS_XML)

libstarter_core_la_SOURCES = internals.h \
			     glib-compat.h \
			     glib-compat.c \
			     error.c \
			     input.c \
			     output.c \
			     mdns-service.c \
			     mysql-client.c \
			     mdns.c \
			     stats.c \
			     stats-collector.c \
			     process-stats-collector.c \
			     client.c \
			     server.c \
			     core.c

libstarter_core_la_CPPFLAGS = $(AM_CPPFLAGS) $(ST_CORE_CFLAGS) \
			      -I$(top_srcdir)/include \
			      -I$(top_builddir)/src \
			      -I$(srcdir)/$(ST_DBUS_GEN_DIR) \
			      -I$(builddir)/$(ST_DBUS_GEN_DIR)
libstarter_core_la_LIBADD = $(ST_CORE_LIBS)
libstarter_core_la_LDFLAGS = -version-info 0:0:0

CLEANFILES = $(ST_DBUS_GEN_FILES)
EXTRA_DIST = $(SERVICE_DBUS_XML) $(DEBUG_DBUS_XML)

starterdbusdir = $(datadir)/starter/dbus
dist_starterdbus_DATA = $(SERVICE_DBUS_XML) $(DEBUG_DBUS_XML)
