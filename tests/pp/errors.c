// Diagnostics, with the include chain and the output around them
#include "errors.h"
#define
#define 1
#define defined
#define F(x, x) x
#define G(x
#define H(x) #y
#define I ## x
#define J x ##
#define K 1
#define K 2
#undef
#ifdef
#endif
#else
#elif 1
#if
#endif
#if 1 +
#endif
#if (1
#endif
#if 1 / 0
#endif
#if 1.0
#endif
#bogus
#warning a warning
#error an error
#line x
#include
// a missing header is fatal: missing.c
#define T(a, b) a b
T(1)
T(1, 2, 3)
T(1,
#pragma GCC warning "from pragma"
#pragma GCC error "error from pragma"
_Pragma(1)
#define P(a, b) a ## b
P(+, -)
__has_include(<x>)
#if 1
unterminated
