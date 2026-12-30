// Implicit function declarations and builtins
void a(void) { foo(1); bar(); baz(); }
void foo(int x) { }
int bar(void) { return 0; }
int baz;
void c(void) { strlen("x"); }
int strlen;
int g(int a, h(int b, 2));
size_t __builtin___strlcpy_chk(char *d, const char *s, size_t n, size_t m);
int __builtin___strlcpy_chk(char *d, const char *s, size_t n, size_t m);
int __builtin_object_size(int);
int __builtin_expect(long, long);
int __builtin_memcpy(void);
int memcpy(void);
void f(void){ int x = __builtin_ia32_foo(1) + yy; int *p = __builtin_ia32_foo(2); __builtin_ia32_foo; __builtin_zzz(1); __builtin_ppc_x(1)(2); }
void g(void) { __builtin_ia32_foo(3); }
