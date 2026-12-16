/*
 * SPDX-FileCopyrightText: 2026 Mauritius Clemens <gitlab@janitor.chat>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

// MSVC has no #include_next. Let espeak-ng use its own Windows shims
// for endian.h, getopt.h and unistd.h.
#ifndef __has_include_next
#define __has_include_next(header) 0
#endif
