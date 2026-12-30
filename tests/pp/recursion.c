// A macro is not expanded inside its own expansion, and a name of a
// disabled macro stays unexpanded wherever it goes later
#define foo foo
foo
#define a b
#define b a
a b
#define f(x) x g
#define g f
f(1)(2)(3)
#define h(x) h(x)
h(h(1))
#define lparen (
#define call(m) m lparen 1 )
call(h)
#define id(x) x
#define self id(self)
self id(self) id(id(self))
#define AA BB
#define BB AA
id(AA) id(id(BB))
// The name painted while an argument is expanded stays painted
#define q(x) x q
q(q)(1)
#define fn(x) x
#define fnname fn
fnname(fn)(2)
#define NIL(x) x
#define G_0(arg) NIL(G_1)(arg)
#define G_1(arg) NIL(arg)
G_0(42)
