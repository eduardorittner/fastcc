// GNU attributes between a definition's declarator and its body
static inline int f(int i) __attribute__((unused)) { return i; }
int g(int i) __attribute__((deprecated)) { return undeclared; }
