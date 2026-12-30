// #if arithmetic in intmax_t and uintmax_t, defined, the elif family, and
// skipped groups, whose bad tokens and directives are not looked at
#if 1 + 2 * 3 == 7 && (8 >> 1) == 4 && -1 < 0 && ~0 == -1
ok1
#endif
#if -1 > 0u
ok2
#endif
#if 18446744073709551615u == -1 && 0x7fffffffffffffff + 0 > 0
ok3
#endif
#if 'a' == 97 && '\377' < 0 && u'x' == 120 && L'\0' == 0
ok4
#endif
#if (2 || 1 / 0) && !(0 && 1 / 0) && (0 ? 1 / 0 : 3) == 3
ok5
#endif
#if 1 ? 2u : -1, 0
no
#elif (1, 2) == 2
ok6
#endif
#define D
#if defined D && defined(D) && !defined E && !defined(E)
ok7
#endif
#if undefined_name == 0 && true == 0
ok8
#endif
#ifdef D
ok9
#elifdef D
no
#else
no
#endif
#ifndef D
no
#elifndef E
ok10
#endif
#if 0
#error not run
#bogus directive
' unterminated character
" unterminated string
#if 1
#else
#endif
#elif 1
ok11
#else
no
#endif
#if 0
#elif 0
#elif 2 > 1
ok12
#endif
#define ZERO 0
#define EXPR (ZERO + 1)
#if EXPR
ok13
#endif
#define F(x) (x * 2)
#if F(3) == 6 && F(F(1)) == 4
ok14
#endif
#if 0x10 == 16 && 010 == 8 && 0b11 == 3 && 1'000 == 1000
ok15
#endif
#if (-9223372036854775807 - 1) / -1 < 0
ok16
#endif
#if __STDC__ && __STDC_VERSION__ >= 199901L && __STDC_HOSTED__
ok17
#endif
