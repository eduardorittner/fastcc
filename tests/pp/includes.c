// flags: -Iinc/a -Iinc/b -iquoteinc/q -isysteminc/sys -idirafterinc/after -include inc/forced.h
// Header search: quoted names next to the file first, then -iquote, then
// the angled list; #include_next goes on from the directory after; guards
// and #pragma once keep a header to one entry
#include "local.h"
#include "quoted.h"
#include <both.h>
#include <both.h>
#include "once.h"
#include "once.h"
#include "inc/once.h"
#include <system.h>
#include <late.h>
#define HEADER <both.h>
#include HEADER
#define Q(x) #x
#define XQ(x) Q(x)
#include XQ(local.h)
#define ANGLE(x) <x.h>
#include ANGLE(system)
#if __has_include(<both.h>) && __has_include("quoted.h") && !__has_include(<quoted.h>)
has_include
#endif
#if __has_include(<late.h>) && __has_include(HEADER)
has_include_macro
#endif
#ifdef GUARD_A
guard_kept_a
#endif
forced_value = FORCED
end
