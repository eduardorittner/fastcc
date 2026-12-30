// ## and its operands: placemarkers, GNU comma swallowing, and pastes that
// form one token
#define cat(a, b) a ## b
#define xcat(a, b) cat(a, b)
cat(x, y) cat(, y) cat(x, ) cat(, ) cat(1, 2) cat(.,.) cat(<, <=) cat(-, >)
cat(%:, %:) cat(<:, :>) cat(L, 'a') cat(u8, "s") cat(1e, +) cat(0x, 1p-3)
xcat(xcat(1, 2), 3) cat(cat, (1, 2))
#define three(a, b, c) a ## b ## c
three(1, 2, 3) three(, , 3) three(a, , ) three(, , )
#define e1(fmt, ...) printf(fmt, ## __VA_ARGS__)
e1("x") e1("x", 1) e1("x", 1, 2) e1("x", )
#define e2(fmt, args...) printf(fmt , ## args)
e2("y") e2("y", 3, 4)
#define e3(...) f(a, ## __VA_ARGS__)
e3() e3(1)
#define va(...) [__VA_ARGS__]
va() va(1) va(1, 2) va( , ) va((a, b), c)
#define empty
#define ae(x) [x]
ae(empty) ae( ) ae(())
#define pp_left(x) x ## _suffix
#define pp_right(x) prefix_ ## x
pp_left(id) pp_right(id) pp_left() pp_right()
#define hh # ## #
#define str(x) #x
#define xstr(x) str(x)
xstr(hh)
#define paste_arg(x) cat(x, x)
paste_arg(ab) paste_arg()
