/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * NIO_API: what native-io exports. A shared build defines NIO_BUILD_SHARED (Windows: dllexport); an
 * app that links the static library, or builds it into its own shared library and exports it from
 * there, defines NIO_STATIC (or NIO_EXPORT to re-export from its own DLL). */
#ifndef NIO_API_H
#define NIO_API_H

#if defined(_WIN32)
#  if defined(NIO_BUILD_SHARED) || defined(NIO_EXPORT)
#    define NIO_API __declspec(dllexport)
#  elif defined(NIO_STATIC)
#    define NIO_API
#  else
#    define NIO_API __declspec(dllimport)
#  endif
#else
#  define NIO_API __attribute__((visibility("default")))
#endif

#endif
