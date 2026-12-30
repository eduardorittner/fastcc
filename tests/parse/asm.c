// asm statements: operands are expressions, labels are uses
void f(int *p) {
  int a;
  __asm__ volatile("x" : "=r"(zz), "=r"(yy) : "r"(ww));
  __asm__("x" : "=r"(a) : "r"(q1) : "memory");
  __asm__("x" :: "r"(q2));
  __asm__("x" : [o] "=r"(a) : [i] "r"(q3), "r"(q4));
  __asm__("x" : "=r"(a) : "r"(*p) : "cc", "memory");
  __asm__ goto("x" :::: lbl, nolbl);
  __asm__("x" : 3(a));
  __asm__(1);
  __asm__("x" : "r"(a) "r"(a));
lbl:;
}
