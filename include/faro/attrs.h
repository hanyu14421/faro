/* Faro — standard-only attribute spellings.
 * No GNU extensions. The build compiles a probe (see meson.build) and writes
 * FARO_HAVE_C23_ATTRS into faro_config.h on the include path; compilers that
 * lack the attributes, or sources compiled outside the build, get empty
 * macros so the C18 fallback stays warning-free.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_ATTRS_H
#define FARO_ATTRS_H

#ifdef __has_include
#if __has_include(<faro_config.h>)
#include <faro_config.h>
#endif
#endif

#if defined(FARO_HAVE_C23_ATTRS) && FARO_HAVE_C23_ATTRS
#define FARO_NODISCARD [[nodiscard]]
#define FARO_MAYBE_UNUSED [[maybe_unused]]
#define FARO_FALLTHROUGH [[fallthrough]]
#else
#define FARO_NODISCARD
#define FARO_MAYBE_UNUSED
#define FARO_FALLTHROUGH ((void)0)
#endif

#endif /* FARO_ATTRS_H */
