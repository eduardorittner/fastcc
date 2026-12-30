// A guard with #if !defined, and a comment before it
#if !defined(GUARD_B)
#define GUARD_B
both_b __FILE__ __INCLUDE_LEVEL__
#if __has_include_next(<both.h>)
#include_next <both.h>
#else
no_more_both
#endif
#endif
