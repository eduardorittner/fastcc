// Pragmas pass through unexpanded, as Clang prints them, but for the ones it
// runs; _Pragma makes one from a string, even in a macro
#define N 4
#pragma omp parallel for N
#pragma GCC diagnostic push
#pragma GCC diagnostic pop
#pragma clang diagnostic pop
#pragma STDC FP_CONTRACT ON
#pragma pack(push, N)
#pragma once
#pragma mark - section
#pragma message("hello")
#pragma message "joined" " text"
#pragma GCC poison
#pragma push_macro("N")
#undef N
#define N 5
N
#pragma pop_macro("N")
N
_Pragma("pack(pop)") after
#define DO_PRAGMA(x) _Pragma(#x)
#define UNROLL(n) DO_PRAGMA(unroll n)
before UNROLL(8) after
_Pragma("message(\"escaped \\\"quote\\\"\")")
#ident "version"
x _Pragma("weak foo") y
