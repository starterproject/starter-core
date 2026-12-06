/*
 * libstarter-core - core.c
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

#include <gio/gio.h>

#include <starter/defs.h>
#include <starter/service-dbus.h>

#include "internals.h"

gchar *
st_peer_connection_info (GDBusConnection * connection)
{
  GCredentials *credentials;
  gchar *cred = NULL;
  const gchar *unique;
  gchar *info;

  if (connection == NULL)
    return g_strdup ("(null)");

  credentials = g_dbus_connection_get_peer_credentials (connection);
  if (credentials != NULL)
    cred = g_credentials_to_string (credentials);

  unique = g_dbus_connection_get_unique_name (connection);
  if (cred != NULL && unique != NULL && *unique != '\0')
    info = g_strdup_printf ("%s unique=%s", cred, unique);
  else if (cred != NULL)
    info = g_steal_pointer (&cred);
  else if (unique != NULL && *unique != '\0')
    info = g_strdup_printf ("tcp unique=%s", unique);
  else
    info = g_strdup ("tcp:(no credentials)");

  g_free (cred);
  return info;
}

/* Must stay in lockstep with STUnit order in defs.h. */
static const gchar *const st_unit_tokens[ST_UNIT_N_UNITS] = {
  [ST_UNIT_NULL] = "null",
  [ST_UNIT_CELSIUS] = "celsius",
  [ST_UNIT_PERCENT] = "percent",
  [ST_UNIT_BAR] = "bar",
  [ST_UNIT_ONOFF] = "onoff",
  [ST_UNIT_ENUM] = "enum",
  [ST_UNIT_V] = "v",
  [ST_UNIT_W] = "w",
  [ST_UNIT_VAR] = "var",
  [ST_UNIT_KW] = "kw",
  [ST_UNIT_WH] = "wh",
  [ST_UNIT_KWH] = "kwh",
  [ST_UNIT_SECONDS] = "seconds",
  [ST_UNIT_MINUTES] = "minutes",
  [ST_UNIT_HOURS] = "hours",
  [ST_UNIT_FAHRENHEIT] = "fahrenheit",
  [ST_UNIT_KELVIN] = "kelvin",
  [ST_UNIT_PA] = "pa",
  [ST_UNIT_HPA] = "hpa",
  [ST_UNIT_KPA] = "kpa",
  [ST_UNIT_MPA] = "mpa",
  [ST_UNIT_MBAR] = "mbar",
  [ST_UNIT_PSI] = "psi",
  [ST_UNIT_ATM] = "atm",
  [ST_UNIT_MV] = "mv",
  [ST_UNIT_KV] = "kv",
  [ST_UNIT_A] = "a",
  [ST_UNIT_MA] = "ma",
  [ST_UNIT_KA] = "ka",
  [ST_UNIT_OHM] = "ohm",
  [ST_UNIT_HZ] = "hz",
  [ST_UNIT_VA] = "va",
  [ST_UNIT_KVA] = "kva",
  [ST_UNIT_KVAR] = "kvar",
  [ST_UNIT_MW] = "mw",
  [ST_UNIT_J] = "j",
  [ST_UNIT_KJ] = "kj",
  [ST_UNIT_MJ] = "mj",
  [ST_UNIT_MM] = "mm",
  [ST_UNIT_CM] = "cm",
  [ST_UNIT_M] = "m",
  [ST_UNIT_KM] = "km",
  [ST_UNIT_M2] = "m2",
  [ST_UNIT_ML] = "ml",
  [ST_UNIT_L] = "l",
  [ST_UNIT_M3] = "m3",
  [ST_UNIT_G] = "g",
  [ST_UNIT_KG] = "kg",
  [ST_UNIT_T] = "t",
  [ST_UNIT_M_S] = "m_s",
  [ST_UNIT_KM_H] = "km_h",
  [ST_UNIT_RPM] = "rpm",
  [ST_UNIT_L_MIN] = "l_min",
  [ST_UNIT_M3_H] = "m3_h",
  [ST_UNIT_DEGREE] = "degree",
  [ST_UNIT_RADIAN] = "radian",
  [ST_UNIT_LUX] = "lux",
  [ST_UNIT_PPM] = "ppm",
  [ST_UNIT_PPB] = "ppb",
  [ST_UNIT_DB] = "db",
  [ST_UNIT_DBA] = "dba",
  [ST_UNIT_PH] = "ph",
  [ST_UNIT_COUNT] = "count",
  [ST_UNIT_RATIO] = "ratio",
  [ST_UNIT_MS] = "ms",
  [ST_UNIT_DAYS] = "days",
  [ST_UNIT_BPS] = "bps",
  [ST_UNIT_KBPS] = "kbps",
  [ST_UNIT_MBPS] = "mbps",
  [ST_UNIT_BYTE] = "byte",
  [ST_UNIT_KIB] = "kib",
  [ST_UNIT_MIB] = "mib",
  [ST_UNIT_GIB] = "gib",
};

typedef struct
{
  guint64 bit;
  const gchar *token;
  const gchar *alias;		/* optional hyphen form, or NULL */
} StIoFlagToken;

static const StIoFlagToken st_io_flag_tokens[] = {
  {ST_IO_FLAG_MANUAL_OVERRIDE, "manual_override", "manual-override"},
  {ST_IO_FLAG_SOFTWARE_OVERRIDE, "software_override", "software-override"},
  {ST_IO_FLAG_NO_HISTORY, "no_history", "no-history"},
  {ST_IO_FLAG_USR1, "usr1", NULL},
  {ST_IO_FLAG_USR2, "usr2", NULL},
  {ST_IO_FLAG_USR3, "usr3", NULL},
  {ST_IO_FLAG_USR4, "usr4", NULL},
};

const gchar *
st_unit_to_string (STUnit unit)
{
  if ((guint) unit >= (guint) ST_UNIT_N_UNITS)
    return NULL;
  return st_unit_tokens[unit];
}

gboolean
st_unit_from_string (const gchar * str, STUnit * unit)
{
  gchar *key;
  guint i;

  g_return_val_if_fail (unit != NULL, FALSE);

  if (str == NULL || *str == '\0')
    return FALSE;

  key = g_ascii_strdown (str, -1);
  g_strstrip (key);
  if (*key == '\0')
    {
      g_free (key);
      return FALSE;
    }

  for (i = 0; i < (guint) ST_UNIT_N_UNITS; i++)
    {
      if (g_strcmp0 (key, st_unit_tokens[i]) == 0)
	{
	  *unit = (STUnit) i;
	  g_free (key);
	  return TRUE;
	}
    }

  g_free (key);
  return FALSE;
}

gchar *
st_io_flags_to_string (guint64 flags)
{
  GString *s;
  guint i;
  guint64 known = 0;

  if (flags == 0)
    return g_strdup ("");

  s = g_string_new (NULL);
  for (i = 0; i < G_N_ELEMENTS (st_io_flag_tokens); i++)
    {
      if (flags & st_io_flag_tokens[i].bit)
	{
	  if (s->len > 0)
	    g_string_append_c (s, ',');
	  g_string_append (s, st_io_flag_tokens[i].token);
	  known |= st_io_flag_tokens[i].bit;
	}
    }

  if ((flags & ~known) != 0)
    {
      if (s->len > 0)
	g_string_append_c (s, ',');
      g_string_append_printf (s, "0x%llx",
			      (unsigned long long) (flags & ~known));
    }

  return g_string_free (s, FALSE);
}

static gboolean
st_io_flag_token_match (const gchar * token, guint64 * bit_out)
{
  guint i;

  for (i = 0; i < G_N_ELEMENTS (st_io_flag_tokens); i++)
    {
      if (g_strcmp0 (token, st_io_flag_tokens[i].token) == 0
	  || (st_io_flag_tokens[i].alias != NULL
	      && g_strcmp0 (token, st_io_flag_tokens[i].alias) == 0))
	{
	  *bit_out = st_io_flag_tokens[i].bit;
	  return TRUE;
	}
    }
  return FALSE;
}

gboolean
st_io_flags_from_string (const gchar * str, guint64 * flags)
{
  gchar *copy;
  gchar *norm;
  gchar **tokens;
  guint64 out = ST_IO_FLAG_NULL;
  guint i;

  g_return_val_if_fail (flags != NULL, FALSE);

  if (str == NULL || *str == '\0')
    {
      *flags = ST_IO_FLAG_NULL;
      return TRUE;
    }

  /* Numeric (decimal or 0x…) */
  {
    gchar *end = NULL;
    guint64 v;

    v = g_ascii_strtoull (str, &end, 0);
    if (end != str && end != NULL && *end == '\0')
      {
	*flags = v;
	return TRUE;
      }
  }

  copy = g_strdup (str);
  for (norm = copy; *norm != '\0'; norm++)
    {
      if (*norm == '|')
	*norm = ',';
    }

  tokens = g_strsplit (copy, ",", -1);
  g_free (copy);

  for (i = 0; tokens[i] != NULL; i++)
    {
      gchar *token;
      guint64 bit = 0;

      g_strstrip (tokens[i]);
      if (*tokens[i] == '\0')
	continue;

      token = g_ascii_strdown (tokens[i], -1);
      if (!st_io_flag_token_match (token, &bit))
	{
	  g_free (token);
	  g_strfreev (tokens);
	  return FALSE;
	}
      out |= bit;
      g_free (token);
    }

  g_strfreev (tokens);
  *flags = out;
  return TRUE;
}

__attribute__((constructor))
     void starter_core_init (void)
{
  LOGD ("initialize library");
}

__attribute__((destructor))
     void starter_core_fini (void)
{
  LOGD ("finalize library");
}
