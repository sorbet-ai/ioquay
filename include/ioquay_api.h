/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * IOQ_API: what ioquay exports. A shared build defines IOQ_BUILD_SHARED (Windows: dllexport); an
 * app that links the static library, or builds it into its own shared library and exports it from
 * there, defines IOQ_STATIC (or IOQ_EXPORT to re-export from its own DLL). */
#ifndef IOQ_API_H
#define IOQ_API_H

#if defined(_WIN32)
#  if defined(IOQ_BUILD_SHARED) || defined(IOQ_EXPORT)
#    define IOQ_API __declspec(dllexport)
#  elif defined(IOQ_STATIC)
#    define IOQ_API
#  else
#    define IOQ_API __declspec(dllimport)
#  endif
#else
#  define IOQ_API __attribute__((visibility("default")))
#endif

#endif
