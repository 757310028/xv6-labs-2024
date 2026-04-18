#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t) kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext-KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP-(uint64)etext, PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);
  
  return kpgtbl;
}

// Initialize the one kernel_pagetable
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch h/w page table register to the kernel's page table,
// and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if(*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  if(va >= MAXVA)
    return 0;

  pte = walk(pagetable, va, 0);
  if(pte == 0)
    return 0;
  if((*pte & PTE_V) == 0)
    return 0;
  if((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if(size == 0)
    panic("mappages: size");
  
  a = va;
  last = va + size - PGSIZE;
  for(;;){
    if((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if(*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if(a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. The mappings must exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for(a = va; a < va + npages*PGSIZE; a += PGSIZE){
    if((pte = walk(pagetable, a, 0)) == 0)
      panic("uvmunmap: walk");
    if((*pte & PTE_V) == 0)
      panic("uvmunmap: not mapped");
    if(PTE_FLAGS(*pte) == PTE_V)
      panic("uvmunmap: not a leaf");
    if(do_free){
      uint64 pa = PTE2PA(*pte);
      kfree((void*)pa);
    }
    *pte = 0;
  }
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t) kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Load the user initcode into address 0 of pagetable,
// for the very first process.
// sz must be less than a page.
void
uvmfirst(pagetable_t pagetable, uchar *src, uint sz)
{
  char *mem;

  if(sz >= PGSIZE)
    panic("uvmfirst: more than a page");
  mem = kalloc();
  memset(mem, 0, PGSIZE);
  mappages(pagetable, 0, PGSIZE, (uint64)mem, PTE_W|PTE_R|PTE_X|PTE_U);
  memmove(mem, src, sz);
}

// Allocate PTEs and physical memory to grow process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;

  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for(a = oldsz; a < newsz; a += PGSIZE){
    mem = kalloc();
    if(mem == 0){
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if(mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R|PTE_U|xperm) != 0){
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if(newsz >= oldsz)
    return oldsz;

  if(PGROUNDUP(newsz) < PGROUNDUP(oldsz)){
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (pte & (PTE_R|PTE_W|PTE_X)) == 0){
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz)/PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;
  // 注意：相比原版，这里删除了 `char *mem` 变量，因为我们不再需要 kalloc 新页。

  // 遍历父进程当前地址空间（大小为 sz）的每一页
  for(i = 0; i < sz; i += PGSIZE){
    // 沿着父页表 old 找到虚拟地址 i 对应的 PTE。0 表示未分配（正常情况不应发生）。
    if((pte = walk(old, i, 0)) == 0)
      panic("uvmcopy: pte should exist");
    // 检查父 PTE 的有效位。即使 walk 找到了 PTE 指针，它也可能是无效的（PTE_V=0）。
    if((*pte & PTE_V) == 0)
      panic("uvmcopy: page not present");
    
    // 提取出这一页对应的物理地址 pa
    pa = PTE2PA(*pte);

    // 【COW 核心逻辑：区分只读页和可写页】
    // 只有原本可写的页（比如数据段、堆、栈）才需要触发 COW 机制。
    if(*pte & PTE_W){
      // 清除父进程 PTE 的写权限位
      *pte &= ~PTE_W;
      // 置上我们自定义的 COW 标记位（在 RSW 位中）。
      // 【非常关键】这一步同时修改了父进程自己的 PTE！
      // 这样父进程随后如果写这一页，也会触发缺页陷入内核。
      *pte |= PTE_COW;
    }
    // 对于原本只读的页（比如代码段 .text），PTE_W 本来就是 0，
    // 不进上面的 if 分支，自然也不会被加上 PTE_COW 标记。
    // 如果谁 bug 了去写只读页，因为 PTE_COW=0，usertrap 会直接 kill 它。

    // 从修改后的父 PTE 中提取出标志位集合 flags。
    // 如果是可写页，此时 flags 里已经是 "去掉 W、加上 COW" 的新状态了。
    flags = PTE_FLAGS(*pte);

    // 【实现共享】子页表直接映射到父进程的物理页 pa，不再调用 kalloc 分配新内存！
    if(mappages(new, i, PGSIZE, pa, flags) != 0){
      // 如果映射失败（比如子页表内存不足），跳转到错误处理。
      goto err;
    }

    // 【维护引用计数】因为子页表现在也指向了 pa，所以该物理页的引用者多了一个。
    // 【顺序关键】kaddref 必须放在 mappages 成功之后！
    // 如果先加引用再 mappages 失败，goto err 走 uvmunmap 减引用，计数就能配平；
    // 如果先加引用再失败，这里又没减，这个 pa 的计数就永久泄漏（多出了 1）。
    kaddref((void*)pa);
  }
  return 0;

 err:
  // 【错误回滚】如果中间某一步 mappages 失败，把之前已经成功映射的子进程页面全部撤销。
  // 第 4 个参数 do_free=1 意味着：对每一页调用 kfree。
  // 而我们改过的 kfree 会把引用计数减 1。
  // 这样一来，前面成功的每一轮 "kaddref(+1)" 都会被这里的 "kfree(-1)" 精准抵消。
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// 处理一个 COW 写入：
// 如果 pagetable[va] 这一页还被多方引用，分配新页、复制、改映射；
// 如果这一页实际上只剩当前进程一个引用者了，直接去掉 COW 标记、置回 PTE_W。
// 返回 0 成功，-1 失败。
int
cow_copy(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;
  uint flags;
  char *mem;

  if(va >= MAXVA)
    return -1;

  pte = walk(pagetable, va, 0);
  if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
    return -1;
  if((*pte & PTE_COW) == 0)
    return -1; // 不是 COW 页，调用方用错了

  pa = PTE2PA(*pte);
  flags = PTE_FLAGS(*pte);

  // 目标新 flags：不再是 COW，恢复可写。
  flags = (flags & ~PTE_COW) | PTE_W;

  if(kgetref((void*)pa) == 1){
    // 本页只剩当前进程一个引用者，直接改标志就够了。
    *pte = PA2PTE(pa) | flags;
  } else {
    // 还有别的引用者，必须分配新页复制过去。
    if((mem = kalloc()) == 0)
      return -1;
    memmove(mem, (char*)pa, PGSIZE);
    *pte = PA2PTE(mem) | flags;
    kfree((void*)pa); // 旧页引用计数 -1
  }

  sfence_vma();
  return 0;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  // 循环拷贝，每次处理一页（或一页内的剩余部分）
  while(len > 0){
    // 目标虚拟地址向下对齐到页边界，得到当前页的起始地址
    va0 = PGROUNDDOWN(dstva);
    if(va0 >= MAXVA)
      return -1;                    // 地址超出最大虚拟地址范围

    // 在页表中查找该虚拟地址对应的 PTE
    pte = walk(pagetable, va0, 0);
    // 有效性检查：PTE 必须存在、有效(V=1)、且用户态可访问(U=1)
    if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
      return -1;

    // ----- COW 处理：若页不可写，尝试分裂 -----
    if((*pte & PTE_W) == 0){
      // 不可写且不是 COW 页 → 真正的只读页，拒绝写入
      if((*pte & PTE_COW) == 0)
        return -1;
      // 是 COW 页：调用 cow_copy 进行分裂（分配新页、复制内容、更新 PTE）
      if(cow_copy(pagetable, va0) < 0)
        return -1;
      // 分裂后 PTE 已改变，重新 walk 获取最新的 PTE（此时应具有 PTE_W）
      pte = walk(pagetable, va0, 0);
      if(pte == 0)
        return -1;
    }

    // 获取物理地址
    pa0 = PTE2PA(*pte);
    // 计算当前页内可拷贝的字节数（从 dstva 到页末尾）
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;                      // 不超过剩余待拷贝长度

    // 将内核数据 src 拷贝到用户物理内存中
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    // 更新剩余长度、源指针、目标虚拟地址，继续循环
    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *) (pa0 + (srcva - va0));
    while(n > 0){
      if(*p == '\0'){
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if(got_null){
    return 0;
  } else {
    return -1;
  }
}
