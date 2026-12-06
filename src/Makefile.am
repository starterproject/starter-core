#
# starter-core - Makefile.am
#
# Copyright (C) 2026 Christian Brunello <brncrs@gmail.com>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.

bin_PROGRAMS = starter-core

starter_core_SOURCES = internals.h rules.y lex.l main.c mdns.c expr.c var.c engine.c \
	task.h task.c task-manager.h task-manager.c task-worker.h task-worker.c \
	task-jobs.h task-jobs.c

if ENABLE_DEBUG_SERVER
starter_core_SOURCES += debug-server.h debug-server.c
DEBUG_XML = $(top_srcdir)/data/dbus/org.starter.Core.Debug.xml
BUILT_SOURCES = debug-introspection.inc
CLEANFILES = debug-introspection.inc
debug-introspection.inc: $(DEBUG_XML)
	$(AM_V_GEN)$(SED) -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' \
	  $(DEBUG_XML) > $@
starter_core-debug-server.$(OBJEXT): debug-introspection.inc
endif

starter_core_CPPFLAGS = $(AM_CPPFLAGS) $(ST_CORE_CFLAGS) \
			-I$(top_srcdir)/include \
			-I$(top_srcdir)/lib \
			-I$(builddir)
starter_core_LDADD = $(ST_CORE_LIBS) -L$(top_builddir)/lib -lstarter-core -lm
starter_core_LDFLAGS = 

AM_YFLAGS = -d

EXTRA_DIST = schemas/org.starter.gschema.xml \
	$(top_srcdir)/data/dbus/org.starter.Core.Debug.xml

gsettings_SCHEMAS = schemas/org.starter.gschema.xml
@GSETTINGS_RULES@
