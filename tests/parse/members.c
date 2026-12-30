// Members: const through a pointer reaches an array's elements; packing
struct st { int n; char chars[10]; };
void f(const struct st *sp, int i) {
  _Static_assert(__builtin_types_compatible_p(__typeof(&sp->chars[i]), const char *), "a");
  _Static_assert(__builtin_types_compatible_p(__typeof(&sp->n), const int *), "c");
  sp->n = 1;
}
#pragma pack(push, 4)
struct A { int a; long b; };
#pragma pack(pop)
_Static_assert(sizeof(struct A) == 12, "packed");
struct B { int a; long b; };
_Static_assert(sizeof(struct B) == 16, "natural");
_Static_assert(sizeof(struct B) == 12, "fails");
