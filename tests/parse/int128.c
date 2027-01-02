// 128-bit constants wider than 64 bits fold exactly
typedef __int128 ti;
typedef unsigned __int128 tu;
_Static_assert(((tu)1 << 64) != 0, "");
_Static_assert(!((tu)1 << 64) == 0, "");
_Static_assert((ti)((tu)1 << 127) < 0, "");
_Static_assert(((tu)-1 >> 64) == 18446744073709551615ULL, "");
_Static_assert((tu)18446744073709551615ULL + 1 == (tu)1 << 64, "");
_Static_assert(-(ti)(-9223372036854775807LL - 1) > 0, "");
_Static_assert((unsigned long)(((tu)5 << 64) | 9) == 9, "");
_Static_assert((tu)1e30 / 1000000000000000ULL == 1000000000000000ULL, "");
_Static_assert((double)((tu)1 << 100) == 0x1p100, "");
static tu wide = (tu)3 << 100;
static const tu kw = (tu)1 << 100;
int a[(int)(kw >> 98)];
_Static_assert(sizeof(a) == 4 * sizeof(int), "");
_Static_assert(((tu)1 << 64) == 0, "fails");
