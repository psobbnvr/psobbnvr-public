#pragma once

// Timing marks for profiling one game update. The macros are empty unless
// the timing is compiled in, so the call sites compile away.


#define PERF_PIECE(name) ((void)0)
#define PERF_NEXT(name) ((void)0)
#define PERF_CALL(kind) ((void)0)
#define PERF_NOTE(...) ((void)0)
#define PERF_DUPLICATE() ((void)0)
#define PERF_EYE() ((void)0)
#define PERF_SAMPLE_GPU() ((void)0)

