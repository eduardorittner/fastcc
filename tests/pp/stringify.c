// # makes one string literal: spaces between tokens become one, none at
// the ends, and \ and " are escaped in string and character literals only
#define str(x) #x
#define xstr(x) str(x)
str(a) str( a  +   b ) str() str(  ) str("s") str('\'') str("\"\\" '"')
str(L"wide" u8"utf8" U'x') str(\n) str(a\b) str(@) str(/* c */ x /* d */)
str( leading) str(trailing ) str(a
b
c)
str(,) str((a, b)) str([a, b])
#define two(a, b) #a #b
two(1, 2) two(, ) two(  x  ,  y  )
#define va(...) #__VA_ARGS__
va() va(a) va(a,b) va( a , b ) va(a, , b)
#define v1 1
xstr(v1) str(v1) xstr(__LINE__)
#define ucn(x) #x
ucn(é) ucn("é")
