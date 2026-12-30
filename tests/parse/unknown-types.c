// Identifiers that are not types where a type belongs: what Clang reports,
// at the places it reports them, and how it recovers
int f1(int a, b);
int f2(*p);
int f3(int, UNK *q);
FOO (*fp)(int);
BAR x(int);
struct S { CURL (*cb)(int); int y; };
void g(void) { UNK2 x; UNK3 *y; z = 1; UNK4 (*w)(int); }
int f4(register r);
int f5(const UNK5 *p) { return (const UNK6 *)p == 0; }
typedef bool (*Hook)(const char *);
bool use_hook(int *);
