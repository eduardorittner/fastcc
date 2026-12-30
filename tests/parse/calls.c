// Calls to undeclared functions: library functions are declared at file
// scope with their own types, others only where they are first called
int f(void) { foo(); return strlen("a"); }
int g(void) { foo(); return strlen("b") + bar(1, 2); }
int h(int a) { return h(); }
int i(int a) { return i(1, 2); }
