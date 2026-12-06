/*
 * libstarter-core - defs.h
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

#ifndef STARTER_DEFS_H_INCLUDED
#define STARTER_DEFS_H_INCLUDED

#include <inttypes.h>
#include <glib.h>

G_BEGIN_DECLS
#define ST_IO_FLAG_NULL              0x0000000000000000ULL
#define ST_IO_FLAG_MANUAL_OVERRIDE   0x0000000000000001ULL
#define ST_IO_FLAG_SOFTWARE_OVERRIDE 0x0000000000000002ULL
#define ST_IO_FLAG_NO_HISTORY        0x0000000000000004ULL
#define ST_IO_FLAG_USR1              0x1000000000000000ULL
#define ST_IO_FLAG_USR2              0x2000000000000000ULL
#define ST_IO_FLAG_USR3              0x4000000000000000ULL
#define ST_IO_FLAG_USR4              0x8000000000000000ULL
#define ST_IO_FLAG_USR_MASK          0xF000000000000000ULL
/**
 * STUnit:
 * @ST_UNIT_NULL: dimensionless / unspecified
 * @ST_UNIT_CELSIUS: temperature, °C
 * @ST_UNIT_PERCENT: percentage, %
 * @ST_UNIT_BAR: pressure, bar
 * @ST_UNIT_ONOFF: binary 0/1
 * @ST_UNIT_ENUM: discrete enumerated value
 * @ST_UNIT_V: voltage, volt
 * @ST_UNIT_W: active power, watt
 * @ST_UNIT_VAR: reactive power, var
 * @ST_UNIT_KW: active power, kilowatt
 * @ST_UNIT_WH: energy, watt-hour
 * @ST_UNIT_KWH: energy, kilowatt-hour
 * @ST_UNIT_SECONDS: time, s
 * @ST_UNIT_MINUTES: time, min
 * @ST_UNIT_HOURS: time, h
 * @ST_UNIT_FAHRENHEIT: temperature, °F
 * @ST_UNIT_KELVIN: temperature, K
 * @ST_UNIT_PA: pressure, pascal
 * @ST_UNIT_HPA: pressure, hectopascal
 * @ST_UNIT_KPA: pressure, kilopascal
 * @ST_UNIT_MPA: pressure, megapascal
 * @ST_UNIT_MBAR: pressure, millibar
 * @ST_UNIT_PSI: pressure, pound-force per square inch
 * @ST_UNIT_ATM: pressure, standard atmosphere
 * @ST_UNIT_MV: voltage, millivolt
 * @ST_UNIT_KV: voltage, kilovolt
 * @ST_UNIT_A: current, ampere
 * @ST_UNIT_MA: current, milliampere
 * @ST_UNIT_KA: current, kiloampere
 * @ST_UNIT_OHM: resistance, ohm
 * @ST_UNIT_HZ: frequency, hertz
 * @ST_UNIT_VA: apparent power, volt-ampere
 * @ST_UNIT_KVA: apparent power, kilovolt-ampere
 * @ST_UNIT_KVAR: reactive power, kilovar
 * @ST_UNIT_MW: active power, megawatt
 * @ST_UNIT_J: energy, joule
 * @ST_UNIT_KJ: energy, kilojoule
 * @ST_UNIT_MJ: energy, megajoule
 * @ST_UNIT_MM: length, millimetre
 * @ST_UNIT_CM: length, centimetre
 * @ST_UNIT_M: length, metre
 * @ST_UNIT_KM: length, kilometre
 * @ST_UNIT_M2: area, square metre
 * @ST_UNIT_ML: volume, millilitre
 * @ST_UNIT_L: volume, litre
 * @ST_UNIT_M3: volume, cubic metre
 * @ST_UNIT_G: mass, gram
 * @ST_UNIT_KG: mass, kilogram
 * @ST_UNIT_T: mass, tonne
 * @ST_UNIT_M_S: speed, metre per second
 * @ST_UNIT_KM_H: speed, kilometre per hour
 * @ST_UNIT_RPM: rotational speed, revolutions per minute
 * @ST_UNIT_L_MIN: volumetric flow, litre per minute
 * @ST_UNIT_M3_H: volumetric flow, cubic metre per hour
 * @ST_UNIT_DEGREE: angle, degree
 * @ST_UNIT_RADIAN: angle, radian
 * @ST_UNIT_LUX: illuminance, lux
 * @ST_UNIT_PPM: concentration, parts per million
 * @ST_UNIT_PPB: concentration, parts per billion
 * @ST_UNIT_DB: level, decibel
 * @ST_UNIT_DBA: A-weighted sound level, dB(A)
 * @ST_UNIT_PH: acidity, pH
 * @ST_UNIT_COUNT: dimensionless count
 * @ST_UNIT_RATIO: dimensionless ratio
 * @ST_UNIT_MS: time, millisecond
 * @ST_UNIT_DAYS: time, day
 * @ST_UNIT_BPS: bit rate, bit/s
 * @ST_UNIT_KBPS: bit rate, kilobit/s
 * @ST_UNIT_MBPS: bit rate, megabit/s
 * @ST_UNIT_BYTE: data size, byte
 * @ST_UNIT_KIB: data size, kibibyte (1024)
 * @ST_UNIT_MIB: data size, mebibyte
 * @ST_UNIT_GIB: data size, gibibyte
 * @ST_UNIT_N_UNITS: sentinel (not a unit); count of valid values
 *
 * Numeric quantity kind for I/O. Append-only — do not reorder.
 */
  typedef enum
{
  ST_UNIT_NULL,
  ST_UNIT_CELSIUS,
  ST_UNIT_PERCENT,
  ST_UNIT_BAR,
  ST_UNIT_ONOFF,
  ST_UNIT_ENUM,
  ST_UNIT_V,
  ST_UNIT_W,
  ST_UNIT_VAR,
  ST_UNIT_KW,
  ST_UNIT_WH,
  ST_UNIT_KWH,
  ST_UNIT_SECONDS,
  ST_UNIT_MINUTES,
  ST_UNIT_HOURS,
  /* Append-only below — do not reorder existing values. */
  ST_UNIT_FAHRENHEIT,
  ST_UNIT_KELVIN,
  ST_UNIT_PA,
  ST_UNIT_HPA,
  ST_UNIT_KPA,
  ST_UNIT_MPA,
  ST_UNIT_MBAR,
  ST_UNIT_PSI,
  ST_UNIT_ATM,
  ST_UNIT_MV,
  ST_UNIT_KV,
  ST_UNIT_A,
  ST_UNIT_MA,
  ST_UNIT_KA,
  ST_UNIT_OHM,
  ST_UNIT_HZ,
  ST_UNIT_VA,
  ST_UNIT_KVA,
  ST_UNIT_KVAR,
  ST_UNIT_MW,
  ST_UNIT_J,
  ST_UNIT_KJ,
  ST_UNIT_MJ,
  ST_UNIT_MM,
  ST_UNIT_CM,
  ST_UNIT_M,
  ST_UNIT_KM,
  ST_UNIT_M2,
  ST_UNIT_ML,
  ST_UNIT_L,
  ST_UNIT_M3,
  ST_UNIT_G,
  ST_UNIT_KG,
  ST_UNIT_T,
  ST_UNIT_M_S,
  ST_UNIT_KM_H,
  ST_UNIT_RPM,
  ST_UNIT_L_MIN,
  ST_UNIT_M3_H,
  ST_UNIT_DEGREE,
  ST_UNIT_RADIAN,
  ST_UNIT_LUX,
  ST_UNIT_PPM,
  ST_UNIT_PPB,
  ST_UNIT_DB,
  ST_UNIT_DBA,
  ST_UNIT_PH,
  ST_UNIT_COUNT,
  ST_UNIT_RATIO,
  ST_UNIT_MS,
  ST_UNIT_DAYS,
  ST_UNIT_BPS,
  ST_UNIT_KBPS,
  ST_UNIT_MBPS,
  ST_UNIT_BYTE,
  ST_UNIT_KIB,
  ST_UNIT_MIB,
  ST_UNIT_GIB,
  ST_UNIT_N_UNITS
} STUnit;

#define ST_INVALID_VALUE G_MAXDOUBLE

/**
 * st_unit_to_string:
 *
 * Returns a static lowercase token (e.g. "celsius", "kwh"), or %NULL if
 * @unit is out of range.
 */
const gchar *st_unit_to_string (STUnit unit);

/**
 * st_unit_from_string:
 *
 * Case-insensitive parse of a unit token into *@unit. Returns %FALSE on
 * unknown / empty / %NULL @str.
 */
gboolean st_unit_from_string (const gchar * str, STUnit * unit);

/**
 * st_io_flags_to_string:
 *
 * Returns a newly allocated comma-separated list of known flag tokens
 * (transfer full). Empty string for zero flags. Unknown residual bits
 * are appended as a hex literal.
 */
gchar *st_io_flags_to_string (guint64 flags);

/**
 * st_io_flags_from_string:
 *
 * Parses comma/pipe-separated flag tokens (and hyphen aliases) or a
 * numeric literal into *@flags. %NULL / empty → %ST_IO_FLAG_NULL.
 */
gboolean st_io_flags_from_string (const gchar * str, guint64 * flags);

G_END_DECLS
#endif /* STARTER_DEFS_H_INCLUDED */
