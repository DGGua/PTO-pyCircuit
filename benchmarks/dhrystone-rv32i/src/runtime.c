/* Minimal freestanding runtime for Dhrystone on RV32I (no M extension):
 * string helpers + software integer division/multiplication
 * (standard compiler-rt style algorithms, public domain equivalent). */

char *strcpy(char *d, const char *s) {
  char *p = d;
  while ((*p++ = *s++) != '\0') { }
  return d;
}

int strcmp(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) { a++; b++; }
  return (int)((unsigned char)*a - (unsigned char)*b);
}

void *memcpy(void *d, const void *s, unsigned n) {
  unsigned char *dp = d;
  const unsigned char *sp = s;
  while (n--) *dp++ = *sp++;
  return d;
}

unsigned __udivsi3(unsigned n, unsigned d) {
  if (d == 0) return 0;
  unsigned q = 0;
  if (n < d) return 0;
  int shift = 0;
  while (!((d << shift) & 0x80000000u) && ((d << shift) < n)) shift++;
  while (shift >= 0) {
    unsigned t = d << shift;
    if (n >= t) { n -= t; q |= 1u << shift; }
    shift--;
  }
  return q;
}

unsigned __umodsi3(unsigned n, unsigned d) {
  unsigned q = __udivsi3(n, d);
  return n - q * d;
}

static unsigned neg(unsigned x) { return ~x + 1u; }

int __divsi3(int a, int b) {
  int sa = a < 0, sb = b < 0;
  unsigned q = __udivsi3(sa ? neg((unsigned)a) : (unsigned)a,
                         sb ? neg((unsigned)b) : (unsigned)b);
  return (sa != sb) ? neg(q) : (int)q;
}

int __modsi3(int a, int b) {
  int sa = a < 0, sb = b < 0;
  unsigned am = sa ? neg((unsigned)a) : (unsigned)a;
  unsigned bm = sb ? neg((unsigned)b) : (unsigned)b;
  unsigned r = am - __udivsi3(am, bm) * bm;
  return sa ? neg(r) : (int)r;
}

int __mulsi3(int a, int b) {
  int sa = a < 0, sb = b < 0;
  unsigned am = sa ? neg((unsigned)a) : (unsigned)a;
  unsigned bm = sb ? neg((unsigned)b) : (unsigned)b;
  unsigned r = 0;
  while (bm) {
    if (bm & 1) r += am;
    am <<= 1;
    bm >>= 1;
  }
  return (sa != sb) ? neg(r) : (int)r;
}
