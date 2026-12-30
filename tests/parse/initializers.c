// Initializers: constants, designators and recovery after a bad element
static const int A = 1;
static const int B = A | 2;
enum { E = 4 };
static const int C = E | 2;
int x;
static int D = x;
struct P { int a, b; void *v[2]; };
struct P p1 = { .a = 1, .v[1] = 0, 3 };
struct P p2 = { .c = 1 };
static const void *const t[] = { &&a, &&b, &&c };
int k = undeclared_after_list;
int *ip = 1;
