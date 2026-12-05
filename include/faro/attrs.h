/* Faro — C23-era attribute spellings with a portable fallback.
 * The build asks for -std=c2x when the compiler has it; older compilers fall
 * back to GNU attributes so the same source stays warning-free.
 * [[noreturn]] stays GNU-spelled: GCC 11 accepts it in C++ but "ignores" it
 * in C, and -Werror=attributes would fail the build.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_ATTRS_H
#define FARO_ATTRS_H

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202000L
#define FARO_NODISCARD [[nodiscard]]
#define FARO_MAYBE_UNUSED [[maybe_unused]]
#define FARO_FALLTHROUGH [[fallthrough]]
#define FARO_NORETURN __attribute__((noreturn))
#elif defined(__GNUC__)
#define FARO_NODISCARD __attribute__((warn_unused_result))
#define FARO_MAYBE_UNUSED __attribute__((unused))
#define FARO_FALLTHROUGH ((void)0)
#define FARO_NORETURN __attribute__((noreturn))
#else
#define FARO_NODISCARD
#define FARO_MAYBE_UNUSED
#define FARO_FALLTHROUGH ((void)0)
#define FARO_NORETURN
#endif

#endif /* FARO_ATTRS_H */
