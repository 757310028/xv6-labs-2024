// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

#define NSUPERPAGE 4                   // 预留 4 个超级页物理块

struct {
  struct spinlock lock;               // 保护数组的并发访问锁
  void *page[NSUPERPAGE];             // 存放每个 2MB 块的起始物理地址
} superpages;

void
superinit(void)
{
  initlock(&superpages.lock, "superpages");   // 初始化自旋锁，后续多核并发时需要

  // 从物理内存顶端开始，向下对齐到 2MB 边界
  uint64 top = SUPERPGROUNDDOWN((uint64)PHYSTOP);

  // 从高地址向低地址依次划出 NSUPERPAGE 个 2MB 块
  for (int i = 0; i < NSUPERPAGE; i++) {
    top -= SUPERPGSIZE;               // 每次减去 2MB，得到当前块的起始地址
    superpages.page[i] = (void *)top; // 将起始地址记录到数组中
  }
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");       // 初始化普通内存分配器的锁

  superinit();                        // 必须先划走超级页区域，再处理普通内存池

  // 计算剩余可用内存的顶端（即超级页区域的下边界）
  uint64 super_start = SUPERPGROUNDDOWN((uint64)PHYSTOP)
                       - (uint64)NSUPERPAGE * SUPERPGSIZE;

  // 将剩余部分 (end 到 super_start) 按 4KB 页加入空闲链表
  freerange(end, (void*)super_start);
}

void *
superalloc(void)
{
  acquire(&superpages.lock);          // 获取锁，防止多核同时分配导致重复分配

  // 遍历数组，寻找可用的超级页块（值非 0 表示空闲）
  for (int i = 0; i < NSUPERPAGE; i++) {
    if (superpages.page[i] != 0) {
      void *r = superpages.page[i];   // 取出物理地址
      superpages.page[i] = 0;         // 清零标记为已分配
      release(&superpages.lock);      // 释放锁

      memset(r, 0, SUPERPGSIZE);      // 将 2MB 块清零，避免泄漏旧数据
      return r;                       // 返回分配好的 2MB 物理块地址
    }
  }

  release(&superpages.lock);          // 没有可用块，释放锁
  return 0;                           // 返回 0 表示分配失败
}

void
superfree(void *pa)
{
  acquire(&superpages.lock);          // 获取锁，保护数组操作

  // 遍历数组，寻找空槽位（值为 0）
  for (int i = 0; i < NSUPERPAGE; i++) {
    if (superpages.page[i] == 0) {
      superpages.page[i] = pa;        // 将归还的物理地址填回槽位
      release(&superpages.lock);      // 释放锁
      return;
    }
  }

  release(&superpages.lock);          // 没有空槽位（理论上不应发生）
  panic("superfree: no slot");        // 槽位已满，触发内核恐慌
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}
