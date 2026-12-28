#pragma once

// Annotations for the few functions whose speed depends on how the compiler treats them. Each
// use answers a measurement (tools/perf/instructions.py shows the difference), not a guess.
//
// MAPSQL_ALWAYS_INLINE: inline this everywhere. For small helpers called once per value in a
// scan's inner loop, which compilers stop inlining when a second caller appears; that cost a
// row-format scan 15% of its instructions.
//
// MAPSQL_LIKELY and MAPSQL_UNLIKELY: which way a condition almost always goes, for error checks
// inside such loops.

#if defined(__GNUC__) || defined(__clang__)
#define MAPSQL_ALWAYS_INLINE [[gnu::always_inline]] inline
#define MAPSQL_LIKELY(condition) __builtin_expect(static_cast<bool>(condition), 1)
#define MAPSQL_UNLIKELY(condition) __builtin_expect(static_cast<bool>(condition), 0)
#elif defined(_MSC_VER)
#define MAPSQL_ALWAYS_INLINE __forceinline
#define MAPSQL_LIKELY(condition) (condition)
#define MAPSQL_UNLIKELY(condition) (condition)
#else
#define MAPSQL_ALWAYS_INLINE inline
#define MAPSQL_LIKELY(condition) (condition)
#define MAPSQL_UNLIKELY(condition) (condition)
#endif
