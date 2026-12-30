// Declarators Clang takes but reports: identifier lists outside a
// definition, implicit int, arrays with bad sizes
int f(a, b);
int (*g(x))(y);
struct M { int h(c); };
int def(a, b) int a; int b; { return a + b; }
fn(void) { return 0; }
char buf[UNDEFINED];
struct L { char name[UNDEFINED2]; int after; };
void vla(int n) { char p[n]; (void)p; }
