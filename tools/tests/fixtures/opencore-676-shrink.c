// Runs the inlined OcShrinkMemoryMap block of OpenCore.efi (VA 0x6a851..0x6a945) under Rosetta
// against synthetic memory maps and compares with a reference merge (no stale tail slot).
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

typedef struct { uint32_t Type, pad; uint64_t Phys, Virt, Pages, Attr; } Desc;  // 40 bytes
#define DS 48
static uint8_t *img;
extern void run_block(void *entry, uint64_t *mapsize, uint64_t *descsize, void *map);
__asm__(
".globl _run_block\n_run_block:\n"
" pushq %rbp\n pushq %rbx\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n"
" subq $0x200, %rsp\n"
" leaq 0x100(%rsp), %rbp\n"
" movq %rcx, -0x60(%rbp)\n"      // map pointer (Desc / start)
" movq %rdx, %rbx\n"             // &DescriptorSize
" movq %rdi, %rax\n"             // entry
" movq %rsi, %rdi\n"             // &MemoryMapSize
" callq *%rax\n"
" addq $0x200, %rsp\n"
" popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rbx\n popq %rbp\n ret\n");

static int canJoin(Desc *p, Desc *d) {
  if (d->Attr != p->Attr || p->Phys + (p->Pages << 12) != d->Phys) return 0;
  int f = (d->Type >= 1 && d->Type <= 4) || d->Type == 7, g = (p->Type >= 1 && p->Type <= 4) || p->Type == 7;
  if (f && g) return 1;
  if ((d->Type == 5 && p->Type == 5) || (d->Type == 6 && p->Type == 6)) return 2;
  return 0;
}
static size_t reference(Desc *in, size_t n, Desc *out) {
  size_t m = 0;
  for (size_t i = 0; i < n; i++) {
    int j = m ? canJoin(&out[m - 1], &in[i]) : 0;
    if (j == 1) { out[m - 1].Type = 7; out[m - 1].Pages += in[i].Pages; }
    else if (j == 2) out[m - 1].Pages += in[i].Pages;
    else out[m++] = in[i];
  }
  return m;
}
static uint8_t buf[DS * 64];
static int runcase(const char *name, Desc *in, size_t n, int expectStale) {
  memset(buf, 0xAB, sizeof buf);
  for (size_t i = 0; i < n; i++) memcpy(buf + i * DS, &in[i], sizeof(Desc));
  uint64_t size = n * DS, ds = DS;
  run_block(img + 0x6a851, &size, &ds, buf);
  Desc ref[64]; size_t m = reference(in, n, ref);
  size_t got = size / DS;
  int ok = (size % DS == 0) && got == m + (size_t)expectStale;
  for (size_t i = 0; ok && i < m; i++) {
    Desc d; memcpy(&d, buf + i * DS, sizeof d);
    if (d.Type != ref[i].Type || d.Phys != ref[i].Phys || d.Pages != ref[i].Pages || d.Attr != ref[i].Attr) ok = 0;
  }
  // count overlapping pairs in the returned map
  int ov = 0;
  for (size_t i = 0; i < got; i++) for (size_t j = i + 1; j < got; j++) {
    Desc a, b; memcpy(&a, buf + i * DS, sizeof a); memcpy(&b, buf + j * DS, sizeof b);
    if (a.Phys < b.Phys + (b.Pages << 12) && b.Phys < a.Phys + (a.Pages << 12)) ov++;
  }
  if (got > m) { Desc t; memcpy(&t, buf + m * DS, sizeof t); printf("  stale slot: type=%u phys=0x%llx pages=0x%llx\n", t.Type, (unsigned long long)t.Phys, (unsigned long long)t.Pages); }
  printf("%-28s in=%zu ref=%zu got=%zu overlaps=%d %s\n", name, n, m, got, ov, ok ? "OK" : "MISMATCH");
  return ok;
}
#define P(x) ((uint64_t)(x) << 12)
int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
  img = mmap(NULL, (len + 0xfff) & ~0xfffL, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (img == MAP_FAILED) { perror("mmap"); return 2; }
  fread(img, 1, len, f); fclose(f);
  if (img[0x6a945] != 0x48) { fprintf(stderr, "unexpected bytes at exit\n"); return 2; }
  img[0x6a945] = 0xC3;  // return to the harness where the block ends
  int patched = img[0x6a941] == 0x0f;  // 0f 1f 40 00 = nopl 0(%rax)
  int st = patched ? 0 : 1, ok = 1;
  Desc surf[] = {
    {7,0,P(0x3),0,0x9d,0xf}, {6,0,P(0xa0),0,0x60,0x800000000000000f}, {7,0,P(0x100),0,0xc1ff,0xf},
    {4,0,P(0xc2ff),0,1,0xf}, {11,0,0xfe010000,0,1,0x8000000000000001},
    {7,0,P(0x104400),0,0x140000-0x104400,0xf}, {2,0,P(0x140000),0,13,0xf}, {7,0,P(0x14000d),0,0x87f800-0x14000d,0xf}};
  ok &= runcase("surface-like tail merge", surf, 8, st);
  Desc mmio_end[] = {{7,0,P(0x100),0,0x100,0xf}, {4,0,P(0x200),0,4,0xf}, {7,0,P(0x204),0,0x100,0xf}, {11,0,P(0xfe000),0,1,1}};
  ok &= runcase("merge mid, unmergeable end", mmio_end, 4, 0);
  Desc two[] = {{7,0,P(0x100),0,0x10,0xf}, {3,0,P(0x110),0,0x10,0xf}};
  ok &= runcase("two mergeable", two, 2, st);
  Desc one[] = {{7,0,P(0x100),0,0x10,0xf}};
  ok &= runcase("single", one, 1, 0);
  Desc rt[] = {{7,0,P(0x100),0,0x10,0xf}, {5,0,P(0x200),0,2,0x800000000000000f}, {5,0,P(0x202),0,3,0x800000000000000f}};
  ok &= runcase("runtime code tail merge", rt, 3, st);
  Desc none[] = {{7,0,P(0x100),0,0x10,0xf}, {0,0,P(0x110),0,0x10,0xf}, {7,0,P(0x120),0,0x10,0xe}};
  ok &= runcase("nothing mergeable", none, 3, 0);
  Desc chain[] = {{6,0,P(0x10),0,1,0x800000000000000f}, {7,0,P(0x100),0,1,0xf}, {1,0,P(0x101),0,1,0xf}, {2,0,P(0x102),0,1,0xf},
                  {0,0,P(0x103),0,1,0xf}, {4,0,P(0x104),0,1,0xf}, {3,0,P(0x105),0,1,0xf}, {7,0,P(0x106),0,9,0xf}};
  ok &= runcase("chains, tail chain of 3", chain, 8, st);
  printf("%s image: %s\n", patched ? "patched" : "original", ok ? "ALL AS EXPECTED" : "FAILED");
  return ok ? 0 : 1;
}
