// Differential execution of GlobalSORA: a table of records that is only read through some fields, written through
// others and indexed in loops, plus a field array with a bounded inner index. The numbers are those of the build
// of clang -O1. The tables are split into one array per field.
// SPLIT: tab.sora
//
// RUN: clang++ -fno-exceptions -ffp-contract=off -fno-unroll-loops -fno-vectorize -fno-slp-vectorize -O1 -std=c++20 %s -S -emit-llvm -o %t.ll
//
// RUN: %foffcc %t.ll %t.base.o
// RUN: clang++ %t.base.o -o %t.base.out
// RUN: %t.base.out | FileCheck %s
//
// RUN: %foffcc %t.ll --print-fir | FileCheck %s --check-prefix=SPLIT
//
#include <cstdio>

struct rec {
  double x;
  double y;
  int id;
  int pad;
  double w[3];
};
static rec tab[100];
static double scale = 1.5;

struct body {
  double pos[3], fill, vel[3], mass;
};
static body bodies[5] = {{{0, 0, 0}, 0, {0, 0, 0}, 39.5}, {{4.8, -1.1, -0.1}, 0, {0.6, 2.8, -0.02}, 0.037},
                         {{8.3, 4.1, -0.4}, 0, {-1.0, 1.8, 0.008}, 0.011}, {{12.8, -15.1, -0.2}, 0, {1.1, 0.8, -0.01}, 0.0017},
                         {{15.3, -25.9, 0.17}, 0, {0.9, 0.6, -0.03}, 0.002}};

__attribute__((noinline)) double run(int n, int rounds) {
  for (int i = 0; i < n; i++) {
    tab[i].x = i * 0.5;
    tab[i].id = i;
    tab[i].w[0] = i;
    tab[i].w[1] = 2 * i;
    tab[i].w[2] = 3 * i;
  }
  double s = 0;
  for (int r = 0; r < rounds; r++) {
    for (int i = 0; i < n; i++) {
      tab[i].y += tab[i].x * scale + tab[i].id;
      s += tab[i].y;
    }
    for (int i = 0; i < n; i++) {
      for (int k = 0; k < 3; k++) {
        s += tab[i].w[k];
      }
    }
    for (rec *p = tab; p != tab + n; p++) {
      s += p->y * 0.25;
    }
    for (rec *p = tab + n; p-- != tab;) {
      s += p->x;
    }
    for (int i = 1; i < 5; i++) {
      for (int k = 0; k < 3; k++) {
        bodies[0].vel[k] -= bodies[i].vel[k] * bodies[i].mass / 39.5;
      }
    }
    for (int i = 0; i < 5; i++) {
      s += bodies[i].mass * (bodies[i].vel[0] * bodies[i].vel[0] + bodies[i].vel[1] * bodies[i].vel[1] +
                             bodies[i].vel[2] * bodies[i].vel[2]) / 2;
      for (int j = i + 1; j < 5; j++) {
        s += bodies[i].pos[0] - bodies[j].pos[0] + bodies[i].mass * bodies[j].mass;
      }
    }
  }
  return s;
}

int main() {
  // CHECK: 161268.814379
  std::printf("%f\n", run(100, 3));
  return 0;
}
