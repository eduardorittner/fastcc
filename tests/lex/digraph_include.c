%:include <stdio.h>
%: include_next <a/b.h>
# import "c.h"
#if __has_include(<d.h>) && __has_include_next( <e.h> )
#endif
x < y > z
