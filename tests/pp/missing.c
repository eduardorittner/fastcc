// A missing header is a fatal error: nothing after it is reported
#define A 1
A
#include "missing.h"
#error not reported
#include "missing2.h"
A
