/*
 * starter-core - test-defs.c
 *
 * Unit/flag string helpers for libstarter-core.
 */

#include <string.h>
#include <glib.h>
#include <starter/defs.h>

static void
test_unit_roundtrip_all (void)
{
  STUnit u;

  for (u = 0; u < ST_UNIT_N_UNITS; u++)
    {
      const gchar *tok;
      STUnit parsed = ST_UNIT_N_UNITS;

      tok = st_unit_to_string (u);
      g_assert_nonnull (tok);
      g_assert_true (st_unit_from_string (tok, &parsed));
      g_assert_cmpint (parsed, ==, u);
    }
}

static void
test_unit_from_string_case (void)
{
  STUnit u = ST_UNIT_N_UNITS;

  g_assert_true (st_unit_from_string ("Celsius", &u));
  g_assert_cmpint (u, ==, ST_UNIT_CELSIUS);
  g_assert_true (st_unit_from_string ("  KWH  ", &u));
  g_assert_cmpint (u, ==, ST_UNIT_KWH);
  g_assert_true (st_unit_from_string ("m_s", &u));
  g_assert_cmpint (u, ==, ST_UNIT_M_S);
}

static void
test_unit_from_string_fail (void)
{
  STUnit u = ST_UNIT_CELSIUS;

  g_assert_false (st_unit_from_string (NULL, &u));
  g_assert_false (st_unit_from_string ("", &u));
  g_assert_false (st_unit_from_string ("   ", &u));
  g_assert_false (st_unit_from_string ("not-a-unit", &u));
}

static void
test_unit_to_string_invalid (void)
{
  g_assert_null (st_unit_to_string (ST_UNIT_N_UNITS));
  g_assert_null (st_unit_to_string ((STUnit) - 1));
}

static void
test_flags_bit_layout (void)
{
  g_assert_cmpuint (ST_IO_FLAG_MANUAL_OVERRIDE, ==, 0x1ULL);
  g_assert_cmpuint (ST_IO_FLAG_SOFTWARE_OVERRIDE, ==, 0x2ULL);
  g_assert_cmpuint (ST_IO_FLAG_NO_HISTORY, ==, 0x4ULL);
}

static void
test_flags_roundtrip_named (void)
{
  guint64 flags;
  gchar *s;

  g_assert_true (st_io_flags_from_string ("manual_override", &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_MANUAL_OVERRIDE);

  g_assert_true (st_io_flags_from_string ("software-override", &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_SOFTWARE_OVERRIDE);

  g_assert_true (st_io_flags_from_string ("no_history", &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_NO_HISTORY);

  g_assert_true (st_io_flags_from_string
		 ("manual_override,software_override|no-history,usr1",
		  &flags));
  g_assert_cmpuint (flags, ==,
		    ST_IO_FLAG_MANUAL_OVERRIDE | ST_IO_FLAG_SOFTWARE_OVERRIDE
		    | ST_IO_FLAG_NO_HISTORY | ST_IO_FLAG_USR1);

  s = st_io_flags_to_string (flags);
  g_assert_cmpstr (s, ==,
		   "manual_override,software_override,no_history,usr1");
  g_free (s);

  s = st_io_flags_to_string (0);
  g_assert_cmpstr (s, ==, "");
  g_free (s);
}

static void
test_flags_empty_and_numeric (void)
{
  guint64 flags = 0xdead;

  g_assert_true (st_io_flags_from_string (NULL, &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_NULL);

  g_assert_true (st_io_flags_from_string ("", &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_NULL);

  g_assert_true (st_io_flags_from_string ("0x4", &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_NO_HISTORY);

  g_assert_true (st_io_flags_from_string ("2", &flags));
  g_assert_cmpuint (flags, ==, ST_IO_FLAG_SOFTWARE_OVERRIDE);
}

static void
test_flags_unknown_token (void)
{
  guint64 flags = 0;

  g_assert_false (st_io_flags_from_string ("no_history,bogus", &flags));
}

static void
test_flags_unknown_bits_hex (void)
{
  gchar *s;
  guint64 weird = ST_IO_FLAG_NO_HISTORY | 0x20ULL;

  s = st_io_flags_to_string (weird);
  g_assert_true (strstr (s, "no_history") != NULL);
  g_assert_true (strstr (s, "0x20") != NULL);
  g_free (s);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/libstarter-core/defs/unit-roundtrip-all",
		   test_unit_roundtrip_all);
  g_test_add_func ("/libstarter-core/defs/unit-from-string-case",
		   test_unit_from_string_case);
  g_test_add_func ("/libstarter-core/defs/unit-from-string-fail",
		   test_unit_from_string_fail);
  g_test_add_func ("/libstarter-core/defs/unit-to-string-invalid",
		   test_unit_to_string_invalid);
  g_test_add_func ("/libstarter-core/defs/flags-bit-layout",
		   test_flags_bit_layout);
  g_test_add_func ("/libstarter-core/defs/flags-roundtrip-named",
		   test_flags_roundtrip_named);
  g_test_add_func ("/libstarter-core/defs/flags-empty-and-numeric",
		   test_flags_empty_and_numeric);
  g_test_add_func ("/libstarter-core/defs/flags-unknown-token",
		   test_flags_unknown_token);
  g_test_add_func ("/libstarter-core/defs/flags-unknown-bits-hex",
		   test_flags_unknown_bits_hex);

  return g_test_run ();
}
