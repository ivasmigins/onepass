/* binary-trees, depth 16 (malloc/free heavy, recursion) */
#include <stdio.h>
#include <stdlib.h>
typedef struct Node { struct Node *l, *r; } Node;
static Node *make(int d) {
  Node *n = malloc(sizeof(Node));
  if (d > 0) { n->l = make(d - 1); n->r = make(d - 1); } else { n->l = n->r = NULL; }
  return n;
}
static int check(Node *n) { return 1 + (n->l ? check(n->l) + check(n->r) : 0); }
static void del(Node *n) { if (n->l) { del(n->l); del(n->r); } free(n); }
int main(void) {
  int maxd = 17, mind = 4;
  Node *stretch = make(maxd + 1); printf("stretch tree of depth %d\t check: %d\n", maxd + 1, check(stretch)); del(stretch);
  Node *longlived = make(maxd);
  for (int d = mind; d <= maxd; d += 2) {
    int iters = 1 << (maxd - d + mind), c = 0;
    for (int i = 0; i < iters; i++) { Node *t = make(d); c += check(t); del(t); }
    printf("%d\t trees of depth %d\t check: %d\n", iters, d, c);
  }
  printf("long lived tree of depth %d\t check: %d\n", maxd, check(longlived));
  return 0;
}
