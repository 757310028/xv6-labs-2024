#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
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

#ifdef LAB_NET
  // PCI-E ECAM (configuration space), for pci.c
  kvmmap(kpgtbl, 0x30000000L, 0x30000000L, 0x10000000, PTE_R | PTE_W);

  // pci.c maps the e1000's registers here.
  kvmmap(kpgtbl, 0x40000000L, 0x40000000L, 0x20000, PTE_R | PTE_W);
#endif  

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
#ifdef LAB_PGTBL
      if(PTE_LEAF(*pte)) {
        return pte;
      }
#endif
    } else {
      if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// 返回虚拟地址 va 对应的 L1 层 PTE 的指针
// alloc != 0 时，如果 L2→L1 的路径不存在则新建 L1 页表
pte_t *
walk_l1(pagetable_t pagetable, uint64 va, int alloc)
{
  // 检查虚拟地址是否超过最大有效范围（39 位）
  if(va >= MAXVA)
    panic("walk_l1");

  // 第一步：获取根页表（L2）中对应 va 的 L2 PTE 指针
  pte_t *pte = &pagetable[PX(2, va)];

  if(*pte & PTE_V) {
    // L2 PTE 有效：提取其中的物理页号，得到下一级（L1）页表的物理地址
    pagetable = (pagetable_t)PTE2PA(*pte);
  } else {
    // L2 PTE 无效：根据 alloc 标志决定是否分配一个新的 L1 页表
    if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
      return 0;                     // 不分配或分配失败，返回空指针

    // 将新分配的 L1 页表清零，避免残留垃圾数据
    memset(pagetable, 0, PGSIZE);

    // 在 L2 PTE 中填入新 L1 页表的物理地址，并设置 PTE_V 标志
    *pte = PA2PTE(pagetable) | PTE_V;
  }

  // 第二步：现在 pagetable 指向 L1 页表，返回其中对应 va 的 L1 PTE 指针
  // 注意：不再继续向 L0 层遍历
  return &pagetable[PX(1, va)];
}

int
mapsuperpage(pagetable_t pagetable, uint64 va, uint64 pa)
{
  // 获取 va 对应的 L1 PTE 指针，若路径不存在则创建中间页表
  pte_t *pte = walk_l1(pagetable, va, 1);
  if(pte == 0)
    return -1;                     // 页表分配失败或路径无法建立

  // 安全性检查：确保该 L1 PTE 之前没有被映射过
  if(*pte & PTE_V)
    panic("mapsuperpage: remap");  // 重复映射同一虚拟地址，触发 panic

  // 构造 L1 叶子 PTE：
  // PA2PTE(pa) 将物理地址转为 PPN 格式
  // 设置 PTE_V（有效）、PTE_R（可读）、PTE_W（可写）、PTE_U（用户可访问）
  // 其中 RWX 非零使 MMU 识别该 PTE 为叶子节点
  *pte = PA2PTE(pa) | PTE_V | PTE_R | PTE_W | PTE_U;

  return 0;                        // 映射成功
}

uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  uint64 mem;
  struct proc *p = myproc();       // 获取当前进程控制块

  // 1. 检查缺页地址是否在堆承诺范围内
  if (va >= p->sz)
    return 0;                      // 超出合法范围，拒绝处理

  va = PGROUNDDOWN(va);            // 将地址向下对齐到 4KB 页边界

  // 2. 检查该页是否已经被映射（防止并发重复分配）
  pte_t *pte = walk(pagetable, va, 0);
  if(pte != 0 && (*pte & PTE_V))
    return 0;
  // 3. 超级页分配分支
  // 条件：va 是 2MB 对齐 且 接下来 2MB 都在进程承诺空间内
  if ((va % SUPERPGSIZE) == 0 && va + SUPERPGSIZE <= p->sz) {
    void *supermem = superalloc(); // 尝试分配一个 2MB 物理块
    if (supermem != 0) {
      // 尝试建立 L1 叶子映射
      if (mapsuperpage(p->pagetable, va, (uint64)supermem) == 0)
        return (uint64)supermem;   // 超级页映射成功，直接返回物理地址

      superfree(supermem);         // 映射失败，归还超级页物理块
    }
    // superalloc 失败或映射失败，均回落至普通 4KB 页分配逻辑
  }

  // 4. 普通 4KB 页分配（原有逻辑）
  mem = (uint64) kalloc();         // 分配一个 4KB 物理页
  if(mem == 0)
    return 0;                      // 物理内存耗尽

  memset((void *) mem, 0, PGSIZE); // 将新页清零

  // 在进程页表中建立 L0 映射，赋予可读、可写、用户可访问权限
  if (mappages(p->pagetable, va, PGSIZE, mem, PTE_W|PTE_U|PTE_R) != 0) {
    kfree((void *)mem);            // 映射失败，释放刚分配的物理页
    return 0;
  }

  return mem;                      // 返回分配的 4KB 物理页地址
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

  // 参数检查：虚拟地址必须是 4KB 对齐的
  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  // 遍历 [va, va + npages*PGSIZE) 范围内的每一页
  for(a = va; a < va + npages*PGSIZE; ) {
    // ----- 超级页检测分支 -----
    // 仅在 2MB 对齐的地址上检查
    if ((a % SUPERPGSIZE) == 0) {
      pte_t *l1pte = walk_l1(pagetable, a, 0);  // 获取 L1 PTE（不分配）

      // 如果是有效的超级页叶子
      if (l1pte != 0 && (*l1pte & PTE_V) && (*l1pte & (PTE_R|PTE_W|PTE_X))) {
        if (do_free) {
          uint64 pa = PTE2PA(*l1pte);     // 提取 2MB 物理块地址
          superfree((void*)pa);           // 归还给超级页池
        }
        *l1pte = 0;                       // 清空 L1 PTE，撤销映射
        a += SUPERPGSIZE;                 // 跳过整个 2MB 范围
        continue;
      }
    }

    // ----- 普通 4KB 页处理（原有逻辑）-----
    // 获取 L0 PTE 指针
    if((pte = walk(pagetable, a, 0)) == 0) {
      a += PGSIZE;
      continue;   // 页表路径不存在，跳过
    }

    // PTE 无效，跳过
    if((*pte & PTE_V) == 0) {
      a += PGSIZE;
      continue;
    }

    // 如果需要释放物理内存，则调用 kfree
    if(do_free){
      uint64 pa = PTE2PA(*pte);
      kfree((void*)pa);                  // 释放普通 4KB 物理页
    }

    *pte = 0;                            // 清空 PTE
    a += PGSIZE;                         // 移动到下一个 4KB 页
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
  int sz;

  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for(a = oldsz; a < newsz; a += sz){
    sz = PGSIZE;
    mem = kalloc();
    if(mem == 0){
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
#ifndef LAB_SYSCALL
    memset(mem, 0, sz);
#endif
    if(mappages(pagetable, a, sz, (uint64)mem, PTE_R|PTE_U|xperm) != 0){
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
  char *mem;

  for(i = 0; i < sz; ) {

    // 只有在 2MB 对齐的地址上，才有可能存在超级页
    if ((i % SUPERPGSIZE) == 0) {

      // 【人话翻译】：
      // 走到父进程(old)的 L1 页表，取出虚拟地址 i 对应的 L1 页表项（PTE），
      // 最后一个参数 0 表示“如果页表不存在就返回空，不要新建”。
      pte_t *l1pte = walk_l1(old, i, 0);

      // 【人话翻译】：
      // 检查取出的 L1 页表项是否同时满足三个条件：
      // 1. 指针不为空（页表路径完整）
      // 2. V 位为 1（该页表项有效）
      // 3. R、W、X 至少有一位为 1（硬件规定：这是叶子节点，不是中间页表）
      if (l1pte != 0 && (*l1pte & PTE_V) && (*l1pte & (PTE_R|PTE_W|PTE_X))) {

        // 从 L1 页表项里提取物理块号，得到父进程 2MB 数据块的起始物理地址
        pa = PTE2PA(*l1pte);

        // 为子进程申请一块新的 2MB 物理内存
        void *supermem = superalloc();
        if (supermem == 0) goto err;

        // 把父进程那 2MB 数据原封不动拷贝到子进程的新块里
        memmove(supermem, (void*)pa, SUPERPGSIZE);

        // 在子进程的页表(new)里，也建立一个 L1 叶子映射，指向这块新内存
        if (mapsuperpage(new, i, (uint64)supermem) != 0) {
          superfree(supermem);
          goto err;
        }

        // 已经处理完这整整 2MB，跳过它，继续处理后面的地址
        i += SUPERPGSIZE;
        continue;
      }
    }

    // ----- 普通 4KB 页处理（原有逻辑）-----
    // 获取父进程 L0 PTE 指针
    if((pte = walk(old, i, 0)) == 0) {
      i += PGSIZE;
      continue;   // 页表路径不存在（懒分配未访问），跳过
    }

    // L0 PTE 条目无效（曾被清空），跳过
    if((*pte & PTE_V) == 0) {
      i += PGSIZE;
      continue;
    }

    pa = PTE2PA(*pte);               // 提取物理页地址
    flags = PTE_FLAGS(*pte);         // 提取权限标志

    // 为子进程分配新的 4KB 物理页
    if((mem = kalloc()) == 0)
      goto err;

    // 复制父进程页内容
    memmove(mem, (char*)pa, PGSIZE);

    // 在子进程页表中建立映射
    if(mappages(new, i, PGSIZE, (uint64)mem, flags) != 0){
      kfree(mem);                    // 映射失败，释放物理页
      goto err;
    }

    i += PGSIZE;                     // 移动到下一个 4KB 页
  }
  return 0;                          // 复制成功

 err:
  // 发生错误，撤销已为子进程建立的映射（以 4KB 页为单位清理）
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

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;
    if((pte = walk(pagetable, va0, 0)) == 0) {
      // printf("copyout: pte should exist 0x%x %d\n", dstva, len);
      return -1;
    }


    // forbid copyout over read-only user text pages.
    if((*pte & PTE_W) == 0)
      return -1;
    
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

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


// 递归打印页表内部函数
// pagetable: 当前页表地址
// level: 2=L2, 1=L1, 0=L0
static void vmprint_level(pagetable_t pagetable, int level)
{
    // 遍历当前页表的 512 个页表项
    for(int i = 0; i < 512; i++)
    {
        pte_t pte = pagetable[i];

        // 只处理有效页表项
        if(pte & PTE_V)
        {
            // 根据层级打印缩进（L2 无缩进，L1 一个 ".."，L0 两个 ".."）
            for(int j = 0; j < (3 - level); j++)
            {
                printf(" ..");
            }

            // 从 PTE 中提取物理地址
            uint64 pa = PTE2PA(pte);
            printf("%d: pte %p pa %p\n", i, (void*)pte, (void*)pa);

            // 如果不是最底层（L0），递归处理下一级页表
            if(level > 0)
            {
                vmprint_level((pagetable_t)pa, level - 1);
            }
        }
    }
}
#ifdef LAB_PGTBL
void
vmprint(pagetable_t pagetable) {
      printf("page table %p\n", pagetable);
    vmprint_level(pagetable, 2);   // 从 L2 开始递归
}
#endif



#ifdef LAB_PGTBL
pte_t*
pgpte(pagetable_t pagetable, uint64 va) {
  vmfault(pagetable, va, 1);   // 没有映射时在这里分配超级页或 4KB 页
  return walk(pagetable, va, 0);
}
#endif


