// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

#define NPAGES ((PHYSTOP - KERNBASE) / PGSIZE)
#define PA2IDX(pa) (((uint64)(pa) - KERNBASE) / PGSIZE)
int pageref[NPAGES];


void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  // 预先把所有计数置 1，freerange 里的 kfree 会把它们减到 0 再归还。
  for(int i = 0; i < NPAGES; i++)
    pageref[i] = 1;
  freerange(end, (void*)PHYSTOP);
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  // 【防御性检查】与 kaddref 完全一致的标准检查：
  // 1. 地址必须 4KB 页对齐
  // 2. 地址不能低于内核代码/数据段末尾
  // 3. 地址不能达到或超过物理内存顶端
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // 【第一段临界区：原子地修改引用计数】
  acquire(&kmem.lock);
  // 【核心逻辑】先对引用计数减 1 (--pageref)，然后判断是否大于 0。
  // 如果 > 0，说明还有别的页表（进程）在引用这一页，不能释放物理内存。
  if(--pageref[PA2IDX(pa)] > 0){
    release(&kmem.lock);
    return; // 直接返回，保护了共享页的数据不被破坏。
  }
  release(&kmem.lock);
  // 注意：此时 --pageref 的结果必定 == 0，说明这是最后一个引用者，真正需要释放该页了。

  // 【非临界区：清空内存数据】
  // Fill with junk to catch dangling refs.
  // 往这 4KB 的页里填满无意义的 1。这是为了暴露"悬空指针"bug：
  // 如果有代码错误地继续使用这个已经被释放的地址，读到的就全是垃圾数据而不是旧的有效数据，容易排查。
  // 【关键细节】这步千万不能在拿着锁的时候做！memset 是对 4KB 内存的大量写入，
  // 如果拿着锁做，会严重阻塞其他 CPU 执行 kalloc/kfree，导致并发性能暴跌。
  memset(pa, 1, PGSIZE);

  // 【类型转换】把这块物理页的起始地址强制转换为空闲链表节点 struct run 的指针。
  // 因为这页马上就要被挂进空闲链表了，而 struct run 里面只有一个 next 指针，非常小，
  // 所以 xv6 巧妙地复用空闲页本身的内存空间来存放这个 next 指针，不额外浪费内存。
  r = (struct run*)pa;

  // 【第二段临界区：将物理页挂回空闲链表】
  acquire(&kmem.lock);
  // 采用头插法：把当前页挂到 kmem.freelist 的最前面。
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

  // 【临界区开始】保护空闲链表的摘除操作和引用计数的修改，保证多核并发下的原子性。
  acquire(&kmem.lock);
  
  // 从空闲链表头部取下一页。如果链表为空，r 就会是 NULL。
  r = kmem.freelist;
  
  if(r){
    // 摘链表：将空闲链表的头指针移动到下一项。
    kmem.freelist = r->next;
    
    // 【COW 核心改动】初始化引用计数。
    // 刚从空闲链表拿下来的页，之前没有人引用它（在 kfree 里已经被减到 0 了）。
    // 现在把它分配给了调用者，调用者就是它的第一个引用者，所以计数必须置为 1。
    // （注意：这里放在 if(r) 里面，因为只有真正分配到了页才需要管计数）
    pageref[PA2IDX(r)] = 1;
  }
  
  // 【临界区结束】尽早释放锁，不要让后面的 memset 阻塞其他 CPU。
  release(&kmem.lock);

  // 【非临界区】清空内存数据。
  if(r)
    // 往这 4KB 的页里填满无意义的 5。和 kfree 里的 memset 一样，是为了暴露"悬空指针"bug，
    // 防止新分配的页里残留上一个进程的敏感数据。
    memset((char*)r, 5, PGSIZE); // fill with junk
    
  // 返回分配到的物理页起始地址。如果没有空闲页了，则返回 NULL。
  return (void*)r;
}

// 给物理页 pa 的引用计数加 1。
// 由 uvmcopy 在共享父页给子进程时调用。
void
kaddref(void *pa)
{
  // 【防御性检查】确保传入的物理地址合法：
  // 1. ((uint64)pa % PGSIZE) != 0 ：地址必须是 4KB 页对齐的，不能是页内偏移。
  // 2. (char*)pa < end          ：地址不能低于内核代码/数据段的末尾（end 是内核链接脚本定义的结束地址）。
  // 3. (uint64)pa >= P	HYSTOP    ：地址不能达到或超过物理内存的顶端。
  // 如果不符合上述任一条件，说明调用方传错了地址，直接触发内核 panic。
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kaddref");

  // 【加锁】kalloc 和 kfree 会被多个 CPU 并发调用，对引用计数的操作必须是原子的。
  // 复用 kmem.lock 这把自旋锁，保证了"读旧值 -> 加 1 -> 写回"这三步不会被其他 CPU 打断。
  acquire(&kmem.lock);
  
  // 【修改计数】通过 PA2IDX 宏将物理地址转换为数组下标，找到对应的槽位并加 1。
  // 例如：pa = 0x80001000，下标 = (0x80001000 - 0x80000000) / 4096 = 1。
  pageref[PA2IDX(pa)]++;
  
  // 【释放锁】让其他等待这把锁的 CPU（比如正在做 kalloc/kfree 的）可以继续执行。
  release(&kmem.lock);
}



// 读取物理页 pa 当前的引用计数。
int
kgetref(void *pa)
{
  int r;
  acquire(&kmem.lock);
  r = pageref[PA2IDX(pa)];
  release(&kmem.lock);
  return r;
}