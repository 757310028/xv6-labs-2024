------

# 第二十讲：Lab 5 任务一——实现 Copy-on-Write fork

------

## 【章节导读】

**我们已经知道什么：**

在 Lab 5 整体概览里，我们已经把 Copy-on-Write 的完整机制推导完毕：

- 当前的 `fork()` 在 `uvmcopy` 里对父进程的每一个物理页做两件事：先 `kalloc()` 申请一块新的物理页，再 `memmove()` 把父进程的页内容原样复制过去。父进程有多少物理页，`fork()` 完成后子进程就多占同样多的物理内存。

  概览里我们接着问：`uvmcopy` 复制出来的这些物理页，什么时候会被真正用到？

  第一个场景：子进程在 `fork()` 返回后立刻调用 `exec()`。`exec()` 的第一步是把当前进程的整个用户地址空间完全丢弃，重新加载新程序。`uvmcopy` 刚申请并复制好的所有物理页，一页内容都还没有被读过，就全被 `exec()` 释放掉了。

  第二个场景：父子进程 `fork()` 之后都只做读操作，谁也不写。子进程每次读到的数据和父进程完全一样。如果父子始终共用同一份物理页，结果与分别持有一份副本没有任何区别——`uvmcopy` 的复制本身是多余的。

  在这两个场景里，`uvmcopy` 分配物理页和执行内容复制的开销都是白花的。

- 解决方法是让父子两张页表先指向同一份物理页，并把它们的 `PTE_W` 都清掉。一旦其中一方写入这一页，CPU 会触发 `scause = 15` 的写缺页，由内核把这一页单独复制一份给写入方。

- 光看 `PTE_W = 0` 判断不出是 COW 页还是真正的只读页，所以我们需要在 PTE 的 RSW（Reserved for Software）位里挑一位自己用，作为"这一页是共享页"的标记。

- 物理页被多张页表共享后，`kfree` 不能无条件归还链表，需要一个引用计数数组记录"当前有几张页表在引用它"，减到 0 才真正归还。

- 概览里还推出了一个需要单独处理的地方。

  我们已经知道：COW 靠的是"有一方试图写 COW 页时，CPU 执行写指令，MMU 检查页表，发现 `PTE_W = 0`，触发写缺页，内核介入，完成物理页的私有复制"。整个机制的触发点，是"CPU 通过 MMU 做内存访问"这一步。

  这里有一个问题：内核自己是否也会往用户内存里写数据？如果有，它走的是不是同一条路？

  以 `read()` 系统调用为例。用户进程调用 `read(fd, buf, n)`，请求内核从磁盘读 n 个字节放到 `buf` 里。内核读完磁盘之后，需要把数据送到用户提供的 `buf` 所在的内存，这由内核函数 `copyout()` 完成。`copyout()` 的实现方式是：先调 `walk()` 手动遍历页表，找到 `buf` 这个虚拟地址对应的 PTE，用 `PTE2PA()` 取出物理地址，然后直接对这个物理地址调 `memmove()` 写入数据。

  关键在于：`memmove()` 操作的是物理地址，这条访问是直接发往物理内存的，不经过 MMU，MMU 也就不会检查 `PTE_W` 的值。即使目标页的 `PTE_W = 0`，`copyout()` 照样能写进去，不会触发任何缺页。

  ```
  普通用户写指令（store 指令）
      │
      ▼
  CPU → 虚拟地址 → MMU 检查 PTE_W
                        │
                        ├─ PTE_W = 1 → 写物理内存，正常完成
                        └─ PTE_W = 0 → 写缺页，内核介入
  
  copyout() 写用户内存
      │
      ▼
  walk() 取 PTE → PTE2PA() 取物理地址
      │
      ▼
  memmove(物理地址, src, n)
      │
      └─ 直接写物理内存，不经过 MMU
         PTE_W 是什么值无所谓，一律写入，不触发任何缺页
  ```

  如果 `copyout()` 的目标页恰好是一个 COW 共享页，`copyout()` 会直接把数据写到那块被父子两张页表共同指向的物理页上，父进程也会同时看到被改动的内容。COW 保证的是"谁写，谁得到私有副本，另一方不受影响"，而这里没有触发任何缺页，内核从未介入，父进程的数据就这样被悄悄改掉了。

  所以 `copyout()` 需要在写入之前主动检查目标页是否是 COW 页。如果是，先完成私有复制，再往子进程的私有副本里写数据。

整体概览里还明确列出了五处改动：`riscv.h` 新定义 `PTE_COW`；`kalloc.c` 新加引用计数；`vm.c` 改写 `uvmcopy`、新实现 `cow_copy`、改写 `copyout`；`trap.c` 改写 `usertrap`；`defs.h` 补声明。

**学完之后我们能做什么：**

能独立实现一套 COW fork 机制，让 `fork` 不再复制物理内存，同时保证父子进程的独立性语义不被破坏。能说清楚一次 `fork` 之后、某一方首次写入共享页时，从陷入到返回的完整路径上每一行代码是谁写的、在哪个文件里。

------

## 一、切换到 cow 分支，确认起点

Lab 5 在独立的 `cow` 分支上。上一讲如果 `traps` 分支（Lab 4 的工作分支）还有未提交改动，先按 Lab 2 概览里教过的 `git add .` + `git commit` 保存。然后：

```bash
cd ~/xv6-labs-2024
git fetch
git checkout cow
make clean
```

切到 `cow` 分支后，`usertrap` 是干净的初始版本（不带之前 Lab 3 任务四加的 `scause == 13 || 15` 分支），`uvmcopy` 也是原始的"每页 kalloc + memmove"版本。这正是我们要改造的起点。

`user/` 目录下多了一个 `user/cowtest.c`，是 Lab 5 专用的 COW 测试程序。

编译启动：

```bash
make qemu
```

进入 xv6 shell，运行第一次：

```
$ cowtest
simple: fork() failed
```

`simple` 测试做的事是：先用 `sbrk` 扩展自己的堆到物理内存的一半以上，然后 `fork`。原始的 `uvmcopy` 要给子进程再复制一份同样大的内存，而此时物理空闲页已经不够了，`kalloc` 返回 0，`uvmcopy` 失败，`fork` 返回 -1。这就是我们要解决的问题。

------

## 二、定义 PTE_COW：从硬件为软件预留的两个位里挑一位

### 2.1 先回顾我们已经知道的 PTE 布局

整体概览里我们已经看过 RISC-V Sv39 的 64 位 PTE 布局：

```Plaintext
63      54 53                 28 27        19 18        10 9   8 7 6 5 4 3 2 1 0
+---------+---------------------+------------+------------+-----+---------------+
| Reserved|        PPN[2]       |   PPN[1]   |   PPN[0]   | RSW | D A G U X W R V |
+---------+---------------------+------------+------------+-----+---------------+
  10 bits         26 bits           9 bits       9 bits    2 bits    8 bits
```

bit 0 到 bit 7 是硬件标志位（`PTE_V` `PTE_R` `PTE_W` `PTE_X` `PTE_U` 等），bit 8 和 bit 9 是 RSW（Reserved for Software），硬件不解释这两位，完全留给我们自己用。

我们在 `kernel/riscv.h` 里已经看到过前面几个标志位的宏定义：

```c
#define PTE_V (1L << 0) // valid
#define PTE_R (1L << 1)
#define PTE_W (1L << 2)
#define PTE_X (1L << 3)
#define PTE_U (1L << 4) // user can access
```

可以看到这里只定义到 `PTE_U`（bit 4），bit 8 和 bit 9 还是空的。我们要用 bit 8 来表示"这一页是 COW 共享页"。

### 2.2 添加 PTE_COW 宏

打开 `kernel/riscv.h`，找到上面那段宏定义，在 `PTE_U` 后面加一行：

```c
#define PTE_V (1L << 0) // valid
#define PTE_R (1L << 1)
#define PTE_W (1L << 2)
#define PTE_X (1L << 3)
#define PTE_U (1L << 4) // user can access
#define PTE_COW (1L << 8) // COW: page is shared and copy-on-write
```

位置就放在 `PTE_U` 这行的下面一行，因为这些 PTE 位宏是连续放在一起的。

选 bit 8 还是 bit 9 不重要，只要落在 RSW 范围（bit 8 或 bit 9）就行，硬件都不会解释它。

到这里 `PTE_COW` 的来源就确定了。下面所有代码里看到 `*pte | PTE_COW` 或者 `*pte & ~PTE_COW`，都是对这一位做置位或清除。

------

## 三、为物理页建立引用计数

### 3.1 为什么必须用数组而不是别的数据结构

整体概览里我们已经确认过：共享之后，内核必须知道"当前有几张页表在引用每一块物理页"。现在要决定这个信息存在哪。

我们已经知道 xv6 把空闲物理内存切成 4KB 的页，页的物理地址范围是从 `KERNBASE`（0x80000000）到 `PHYSTOP`（0x80000000 + 128MB）。这两个常量定义在 `kernel/memlayout.h`：

```c
#define KERNBASE 0x80000000L
#define PHYSTOP (KERNBASE + 128*1024*1024)
```

所以全部物理页的数量是 `(PHYSTOP - KERNBASE) / PGSIZE = 128MB / 4KB = 32768` 个。

现在要给每个物理页配一个计数，最直接的做法是**开一个定长整数数组，下标是物理页号，值是引用计数**。给定一个物理地址 `pa`，算它的下标：

```
下标 = (pa - KERNBASE) / PGSIZE
```

举个具体的算例。假设 `pa = 0x80001000`，下标 `= (0x80001000 - 0x80000000) / 4096 = 1`；`pa = 0x80002000` 对应下标 2。这样数组大小正好覆盖 `[KERNBASE, PHYSTOP)` 的所有物理页，没有浪费。

我们不用链表或其他结构，是因为这里对"给定地址快速找到它的计数"这件事要求是 O(1) 的——每次 `kalloc/kfree` 都要查，频率很高。数组下标查表是最快的。

### 3.2 并发访问需要锁

`kalloc` 和 `kfree` 会被多个 CPU 同时调用。两个 CPU 同时对同一个计数做 "读-修改-写回"，后写的会覆盖先写的，计数就错了。

我们已经知道 xv6 用的是 `spinlock`（自旋锁），原来 `kalloc.c` 里就有一把 `kmem.lock` 保护空闲链表：

```c
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;
```

对引用计数的访问和 `kmem.freelist` 的操作在时序上本来就是连着的（`kalloc` 里先摘页，然后要改计数；`kfree` 里先减计数，减到 0 才挂回链表）。

所以对于我们新构建的数组下表中的变量，最简单的做法是**复用 `kmem.lock`**：任何需要动计数的代码段，都在 `kmem.lock` 的保护下做。这样不用新开一把锁，也不会有死锁问题。

### 3.3 在 kalloc.c 里加引用计数数组

打开 `kernel/kalloc.c`。在文件顶部、`struct run` 定义之后、`kmem` 结构之前，加一段：

```c
// 引用计数：每个物理页一个槽位。
// 下标 = (pa - KERNBASE) / PGSIZE
#define NPAGES ((PHYSTOP - KERNBASE) / PGSIZE)
#define PA2IDX(pa) (((uint64)(pa) - KERNBASE) / PGSIZE)

int pageref[NPAGES];
```

这里 `int` 足够——一个物理页不会被几十亿个进程同时引用。`NPAGES` 和 `PA2IDX` 是我们为了代码清晰新定义的两个宏，`NPAGES` 算出数组大小，`PA2IDX` 把物理地址转成下标。

### 3.4 新加一个接口 kaddref：引用计数加 1

在什么时候会发生"多一个引用"？概览里我们推过：`uvmcopy` 把父进程的某个物理页共享给子进程时，父子两张页表都指向它，引用关系从 1 个变成 2 个。所以需要一个让计数加 1 的接口。

我们把它命名为 `kaddref`，接受一个物理地址：

```c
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

```

> ### 关于防御性检查风格的说明
>
> 笔记中写的：
>
> ```c
> if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
>     panic("kaddref");
> ```
>
> 这种写法是典型的“**卫语句**”风格，在操作系统内核代码中非常常见。
>
> 内核代码倾向于**先排除所有非法情况，让函数主体只处理合法路径**，
>
> 原因如下：
>
> 1. **可读性**：合法逻辑不会嵌套在多层 `if-else` 中，缩进层级更浅。
> 2. **快速失败**：一旦发现调用方传错参数，立即 `panic`，避免错误数据污染后续状态。
> 3. **与 xv6 已有风格一致**：查看 xv6 源码中 `kfree` 原有的检查，正是完全相同的结构：
>
> 我们的 `kaddref` 直接复用了这个检查表达式，保持与原有代码风格的统一。所以“先判断错误再 panic，正常路径继续往下写”是正规内核代码的常见做法，并非特例。

>
>
>---
>
>## 内核 `panic` —— 功能与操作讲解
>
>### 一、`panic` 是什么
>
>`panic` 可以理解为：内核说“我把自己搞坏了，不能再信任任何内部状态了，必须立刻停下来，并告诉你哪里出错了”。
>
>### 二、`panic` 做了哪些事（功能层面）
>
>1. **禁止后续输出使用锁**  
>     内核的输出功能通常需要加锁，防止多个 CPU 同时打印导致字符交错。但 `panic` 发生时，当前 CPU 可能已经持有这把锁，如果再去请求锁就会死锁。所以 `panic` 会强制关闭输出锁机制，让后续的错误信息能直接打印出来。
>
>2. **打印固定前缀和错误消息**  
>     在控制台上输出 `"panic: "`，紧接着输出调用 `panic` 时传入的字符串（例如 `"acquire lock"`、`"kalloc out of memory"`）。这样开发者能立刻知道是哪类问题。
>
>3. **标记系统已经崩溃**  
>     设置一个全局标志（通常叫 `panicked`），这个标志会被底层串口驱动或屏幕驱动检查。一旦发现系统已 panic，其他 CPU 的后续输出请求都会被直接忽略。这能防止多个 CPU 在崩溃后继续乱写屏幕，让最后那条 `panic` 信息保持可见。
>
>4. **让当前 CPU 永远停住**  
>     执行一个死循环（`for(;;)` 或 `while(1)`）。该 CPU 不再响应任何中断，不再调度任何进程，也不再执行任何内核代码。它就像被“冻结”了一样。
>
>### 三、其他 CPU 会怎样
>
>- **如果其他 CPU 还没有调用 `panic`**：  
>  它们可能仍在执行普通代码，但由于共享数据结构可能已被破坏（例如堆管理器的元数据被写坏），它们很快也会触发各自的 `panic`，或者被全局 `panicked` 标志阻止输出。
>- **如果没有额外重启机制**：  
>  整个系统就永远卡在那些死循环里，不再对用户输入、网络、磁盘等做出任何响应。
>
>### 四、用户/开发者会看到什么
>
>- 终端或串口输出类似：
>  ```
>  panic: free: freeing free block
>  ```
>  然后光标停住，不再有任何新的输出，系统完全无响应。
>- 如果运行在模拟器（如 QEMU）或真实硬件上，你需要**手动复位或重启**才能让系统恢复。
>- 在开发环境中，开发者通常会配合调试器（如 GDB）在 `panic` 处打断点，查看调用栈、寄存器、内存内容，从而定位引发 `panic` 的那一行代码。
>
>### 五、什么时候会触发 `panic`
>
>在内核编程中，以下情况常会主动调用 `panic`：
>
>- **断言失败**：例如某个函数要求参数不能为 `NULL`，但传入了 `NULL`。
>- **数据结构约束被破坏**：例如双向链表的 `prev` 指针和 `next` 指针不一致。
>- **内存分配彻底失败**：例如 `kalloc()` 在系统启动后返回不了内存（正常情况不应发生）。
>- **设备进入不可恢复的错误状态**：例如磁盘驱动连续重试多次仍然失败。
>- **执行了不该执行的指令**：例如用户态代码试图执行特权指令，但内核发现当前进程状态异常。
>
>### 六、`panic` 与普通错误返回的区别
>
>| 情况                             | 行为                               | 后果                                |
>| -------------------------------- | ---------------------------------- | ----------------------------------- |
>| 普通错误（如 `open` 文件不存在） | 返回错误码，函数层层上报           | 进程得到 `-1`，可以继续运行其他任务 |
>| 内核 `panic`                     | 停止所有内核活动，输出信息，死循环 | 整个操作系统崩溃，必须重启          |
>
>普通错误属于“预期内的问题”，内核仍然可信。  
>`panic` 属于“内核内部矛盾，自己都无法自洽”，只能认输停下。
>
>### 七、总结（操作层面的理解）
>
>- **调用方式**：内核代码中直接写 `panic("something wrong")`。
>- **执行效果**：  
>  1. 强制关掉输出的锁。  
>  2. 打印 `"panic: something wrong"`。  
>  3. 设置“已崩溃”标志，禁止其他 CPU 再输出。  
>  4. 当前 CPU 陷入死循环，系统冻结。
>- **后续动作**：开发者看到输出后，用调试器或静态分析找到触发 panic 的调用链，修复代码。
>

### 3.5 修改 kfree：先减 1，减到 0 才真正归还

原本的 `kfree` 代码（在 `kernel/kalloc.c` 里）是这样的：

```c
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
```

现在每个物理页可能被多个页表引用，要在挂回链表之前先做一次"减引用计数"：如果减完还大于 0，说明还有别的页表在用它，什么都不做就返回；只有减完等于 0 才走原本的逻辑。

改完的 `kfree` 是这样的： 

```c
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
         // PA2IDX(pa) : 物理地址 → 页索引（如 0x8001A000 → 524578）
 		 // pageref[索引] : 取出该物理页的引用计数
 		 // --pageref[索引] : 引用计数减1，并判断减完后是否 > 0
    release(&kmem.lock);
    return; // 直接返回，保护了共享页的数据不被破坏。
  }
  release(&kmem.lock);
  // 注意：此时 --pageref 的结果必定 == 0，说明这是最后一个引用者，真正需要释放该页了。

  // 【非临界区：清空内存数据】
    //临界区（Critical Section） 是指一段访问共享资源（如全局变量、链表、引用计数数组）的代码
    //这段代码不能同时被多个 CPU / 线程执行，否则会导致数据竞争或状态不一致。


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

```

注意三个细节：

**第一**，两段临界区不能合并成一段。`memset(pa, 1, PGSIZE)` 是对一整个 4KB 的页做内存写入，如果整段时间都拿着 `kmem.lock`，其他 CPU 的 `kalloc/kfree` 就要全部等在这，严重影响并发性能。所以我们先拿锁减计数、判断、放锁；然后不拿锁做 `memset`；最后再拿锁挂链表。

**第二**，减到 0 才 `memset`。不能在临界区外无条件 `memset`——如果计数没减到 0，这一页现在还被别的页表用着，绝对不能往里写 1 覆盖数据。

**第三**，把 `--pageref` 放在临界区里。这保证"读旧值、减 1、写回"这三步对其他 CPU 来说是原子的。

### 3.6 修改 kalloc：分配成功后把新页的计数置 1

原本的 `kalloc`：

```c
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
```

空闲链表里拿下一页 `r` 的时候，这一页还没人引用，计数应该是 0。`kalloc` 把它交给调用者之后，调用者就是它的第一个引用者，计数应该变成 1。

改法是在摘链表的临界区里，顺手把对应计数设为 1：

```c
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

```

`pageref[PA2IDX(r)] = 1` 放在 `if(r)` 分支里，只有真的从链表摘下一页才设置。

### 3.7 必须验证初始化阶段不会出错

这里有一个容易被忽略的坑。`kinit` 在内核启动时会调用 `freerange` 把 `[end, PHYSTOP)` 之间的每一页都传给 `kfree` 放入空闲链表：

```c
void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}
```

问题来了：启动时 `pageref` 数组是全局变量，C 语言默认把全局整型数组初始化为全 0。这时 `freerange` 对每个页调 `kfree`，`kfree` 进去执行 `--pageref[idx]`，结果变成 -1，然后判断 `-1 > 0` 为假，往下走到挂链表的逻辑——看起来似乎能跑通？

但计数已经坏了：这一页现在在空闲链表里，计数是 -1。等它被 `kalloc` 分出去，我们把它设成 1，一切看似正常；但如果它一直没被分出去，后续有地方错误地调了 `kfree` 给这一页，计数变成 -2，这种错误就被完全隐藏了。

更严重的问题是：我们无法区分"引用计数为 0（空闲）"和"引用计数为 -1（初始化路径走过但没人分配过）"。

正确的做法是让 `kinit` 阶段的 `kfree` 也按正常语义运行。方案是**在 `kinit` 开头把所有计数预先置为 1**，这样 `freerange` 里的 `kfree` 减 1 后正好等于 0，正常归还链表：

```c
void
kinit()
{
  initlock(&kmem.lock, "kmem");
  // 预先把所有计数置 1，freerange 里的 kfree 会把它们减到 0 再归还。
  for(int i = 0; i < NPAGES; i++)
    pageref[i] = 1;
  freerange(end, (void*)PHYSTOP);
}
```

这样启动流程是：

```
kinit
  │
  ├─ 把全部 32768 个槽位的 pageref 置为 1
  │
  └─ freerange 对每个物理页调 kfree
        │
        └─ kfree: --pageref == 0 → 挂入空闲链表
```

初始化结束后，空闲链表里的每一页 `pageref` 都精准地等于 0，语义清爽。

### 3.8 小结：kalloc.c 的全部改动

把 3.3 到 3.7 的改动合起来，现在 `kalloc.c` 里的新增和修改是：

```c
// 新增定义
#define NPAGES ((PHYSTOP - KERNBASE) / PGSIZE)
#define PA2IDX(pa) (((uint64)(pa) - KERNBASE) / PGSIZE)
int pageref[NPAGES];

// 新增函数
void kaddref(void *pa) { ... }

// 修改 kinit：开头加预置循环
// 修改 kfree：临界区前置入减计数+判零逻辑
// 修改 kalloc：摘链表成功后置计数 = 1
```

到这里，引用计数这个地基就铺好了。外面调用的人只需要：分到一页 → 计数自动变 1；共享给别人 → 显式调 `kaddref`；不再用 → 调 `kfree`。

------

## 四、补上 defs.h 的声明

`kaddref` 是我们新加的函数，需要在别的文件里调用（后面改 `uvmcopy` 时会用到）。按 xv6 的惯例，跨文件调用的内核函数都要在 `kernel/defs.h` 里声明。

打开 `kernel/defs.h`，找到 `// kalloc.c` 这一段：

```c
// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
```

在后面加一行：

```c
// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
void            kaddref(void *);
```

稍后我们还要新实现一个 `cow_copy` 函数，它会在 `trap.c` 和 `vm.c` 里同时被用到，也要加声明。那一步到时候再说。

------

## 五、改写 uvmcopy：让父子共享物理页

基础设施就绪，现在回到上层。整体概览里我们已经推过：`fork` 时不再复制物理页，而是让子进程页表指向父进程同一份物理页，同时两边的 `PTE_W` 都清掉，加上 `PTE_COW` 标记。

### 5.1 先看原始的 uvmcopy 做什么

原始代码在 `kernel/vm.c`：

```c
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;
  char *mem;

  for(i = 0; i < sz; i += PGSIZE){
    if((pte = walk(old, i, 0)) == 0)
      panic("uvmcopy: pte should exist");
    if((*pte & PTE_V) == 0)
      panic("uvmcopy: page not present");
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if((mem = kalloc()) == 0)
      goto err;
    memmove(mem, (char*)pa, PGSIZE);
    if(mappages(new, i, PGSIZE, (uint64)mem, flags) != 0){
      kfree(mem);
      goto err;
    }
  }
  return 0;

 err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}
```

三件事：

- 第一，遍历父页表每一页；
- 第二，给子进程 `kalloc` 一个新物理页；
- 第三，把父进程这一页内容 `memmove` 到新物理页，然后在子页表里建一条映射。

我们要做的改造是：跳过 `kalloc` 和 `memmove`，让子页表直接映射到父进程原本的物理页；同时按下面的规则处理 PTE 位。

### 5.2 只读页和可写页要分开处理

这里有一个关键细节，必须先想清楚。

父进程的页不都是可写的。比如代码段 `.text` 在 `exec` 加载时本来就是只读（`PTE_W = 0`），常量数据段也是只读。只有数据段、堆栈、堆内存才是 `PTE_W = 1`。

对**原本可写的页**（`PTE_W = 1`）：这是必须触发 COW 的对象。父子共享之后，任何一方写入都应该分裂成两份独立物理页。所以我们要**清掉 `PTE_W`、加上 `PTE_COW`**，然后写入时 `usertrap` 才能识别出"这是 COW，要分裂"。

对**原本只读的页**（`PTE_W = 0`）：本来就不允许写，写了就是程序 bug，按 xv6 原有语义应该 kill 进程。这种页我们**不加 `PTE_COW`**。父子共享它完全没问题（都不写）；如果有哪个进程 bug 了写了它，触发写缺页进入 `usertrap`，检查 PTE_COW = 0，直接 `setkilled`，和原来的行为一致。

但**两种情况都要共享物理页、都要 `kaddref` 加计数**——只读页也是共享的，只是不加 COW 标记而已。

### 5.3 改写后的 uvmcopy

```c
/**
 * uvmcopy - 将父进程的地址空间复制给子进程（写时复制版本）
 * 
 * @param old 父进程的页表指针
 * @param new 子进程的页表指针（初始为空）
 * @param sz  要复制的地址空间大小（字节数，通常是父进程的 sz）
 * 
 * @return 0 表示复制成功，-1 表示失败（失败时会自动回滚已分配资源）
 * 
 * 核心变化：不再深拷贝物理页，而是让父子进程共享同一物理页，
 *          同时清除父进程的 PTE_W 权限，添加 PTE_COW 标记，
 *          实现写时复制（Copy-on-Write）优化。
 */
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

```

和原版对照，关键变化有四点：

**第一**，删掉 `char *mem` 变量，因为不再 `kalloc`。

**第二**，在读取 `flags` 之前，先根据 `*pte & PTE_W` 判断父 PTE 有没有写权限。有就清 `PTE_W`、置 `PTE_COW`——这一步同时修改了父进程的 PTE（非常关键，否则父进程自己写这一页也要能触发 COW）。然后再从修改后的 `*pte` 里取出 `flags`，这样 `flags` 自动就是"去掉 W、加上 COW"的新权限，直接用在子页表的 `mappages` 里。

**第三**，`mappages(new, i, PGSIZE, pa, flags)` 传的是父进程原本的 `pa`，不是新分配的。子页表这条 PTE 和父页表那条 PTE 指向同一个物理页。

**第四**，`mappages` 成功后调用一次 `kaddref((void*)pa)`，引用计数从 1 变 2（或者原本就是 2/3 时再加 1——如果这一页本来就是从别的 fork 共享来的）。

注意 `kaddref` 必须放在 `mappages` 成功之后。如果先加引用计数再 `mappages` 失败，这次加的计数就永远没人减回去了。按现在这个顺序，如果 `mappages` 返回失败 `goto err`，`err` 标签会调 `uvmunmap(new, 0, i/PGSIZE, 1)` 逐个释放前面已经建好的映射，`do_free=1` 参数会让 `uvmunmap` 对每一页调 `kfree`——而 `kfree` 正是减引用计数的入口。每一轮循环里"`mappages` 成功 + `kaddref` +1"和"失败时 `uvmunmap` 里的 `kfree` -1"严格一一对应，计数不会漏。

### 5.4 fork 之后的物理/页表状态图

把改完以后 `fork` 结束的那一瞬间的状态画出来：

```
父进程页表                            子进程页表
┌──────────────────┐                 ┌──────────────────┐
│ VA 0x1000 → PTE  │                 │ VA 0x1000 → PTE  │
│  pa=A            │                 │  pa=A            │
│  PTE_W=0         │                 │  PTE_W=0         │
│  PTE_COW=1 (如原本可写)            │  PTE_COW=1 (如原本可写)           │
├──────────────────┤                 ├──────────────────┤
│ VA 0x2000 → PTE  │                 │ VA 0x2000 → PTE  │
│  pa=B, PTE_W=0   │                 │  pa=B, PTE_W=0   │
│  PTE_COW=0 (原本只读)              │  PTE_COW=0 (原本只读)             │
└──────────────────┘                 └──────────────────┘
         │                                    │
         └──────┬─────────────────────┬───────┘
                │                     │
                ▼                     ▼
          物理页 A (pageref=2)   物理页 B (pageref=2)
```

父进程原本可写的页 A：父子两张 PTE 现在都是 `W=0, COW=1`，共享物理页 A。

父进程原本只读的页 B（比如代码段）：父子两张 PTE 都是 `W=0, COW=0`，共享物理页 B。

两块物理页的 `pageref` 都从 1 变成了 2。

------

## 六、新实现 cow_copy：把一页分裂成两页

### 6.1 为什么要把分裂逻辑抽成独立函数

到目前为止，我们已经知道"分裂"这件事会在两个不同的地方发生：一次是用户程序写共享页时，`usertrap` 检测到 `scause = 15` 的写缺页，需要给写入方复制一份私有页；另一次是 `copyout` 在写用户内存之前，主动检查目标页是否是 COW 页，如果是，也要先做同样的复制。

两边要做的事一模一样：找到那个物理页、分配新页、复制内容、改 PTE。如果在两个地方各写一遍，一旦逻辑要改，两处都要改，很容易漏掉一处。所以把这段逻辑提取成一个独立函数，让 `usertrap` 和 `copyout` 都来调用它。

我们把它命名为 `cow_copy`，定义在 `vm.c` 里，签名是：

```c
int cow_copy(pagetable_t pagetable, uint64 va);
```

输入是"哪张页表"加"哪个虚拟地址"，返回 0 表示成功，-1 表示失败。

### 6.2 第一步：把分裂需要做哪几件事列出来

我们已经知道 COW 分裂要完成这几件事：

```
① 找到 va 对应的 PTE，取出旧物理页地址
② kalloc() 申请一块新物理页
③ memmove() 把旧页内容完整复制到新页
④ 修改这条 PTE：指向新页、清掉 PTE_COW、置上 PTE_W
⑤ 旧物理页的引用计数减 1（调 kfree 完成）
```

在做 ② 之前，还有一组前置检查：`va` 必须在合法范围内，`walk` 必须能找到有效的 PTE，而且这条 PTE 必须确实带着 `PTE_COW`——如果不带，说明调用方判断出了问题，直接返回 -1。

### 6.3 第二步：从引用计数推出一个可以省掉 kalloc 的特殊情况

第三节我们已经建好了引用计数数组，每个物理页都有一个计数，记录当前有几张页表在引用它。

现在考虑这样一个过程：父进程 fork 出子进程，物理页 A 被父子共享，引用计数变成 2。随后父进程退出，`uvmunmap` 在释放地址空间时对 A 调了一次 `kfree`，引用计数减到 1。此时只有子进程一方还在用 A，A 不再是"共享"状态了。

接下来子进程第一次写 A，触发写缺页，进入 `cow_copy`。按照上面的步骤，我们会 `kalloc` 一个新页、把 A 的内容复制过去、改 PTE 指向新页、再 `kfree` 掉旧页 A。

但等一等——旧页 A 的引用计数已经是 1 了，`kfree` 之后会变成 0，A 被归还给空闲链表。我们做的事是：分配新页 B、把 A 复制到 B、释放 A。最终结果是子进程的 PTE 指向 B，B 的内容和 A 完全一样，A 回到空闲链表。

这一个 `kalloc` 加一个 `kfree` 完全可以省掉：既然只剩子进程一个引用者，直接把 PTE 里的 `PTE_COW` 清掉、`PTE_W` 置回来，让子进程继续用原来的 A 就行了，不需要复制任何东西。

```
引用计数 == 1 时：               引用计数 > 1 时：

PTE → 物理页 A                  PTE → 物理页 A（还被别人引用）
         │                               │
         │ 直接改 PTE 标志               │ 必须分配新页 B
         ▼                               │ memmove A → B
PTE → 物理页 A（PTE_W=1）               │ PTE → B，kfree(A)
       不申请新页，不复制                ▼
                                PTE → 物理页 B（PTE_W=1）
```

这个判断要在做 `kalloc` 之前做，所以我们需要一个能读出当前引用计数的接口。

### 6.4 先补 kgetref：读取引用计数

在 `kalloc.c` 里加一个函数，返回物理页当前的引用计数值：

```c
/**
 * kgetref - 获取物理页的当前引用计数
 * 
 * @param pa 物理页起始地址（必须 4KB 对齐）
 * 
 * @return 该物理页当前有多少个进程/页表在引用
 * 
 * 注意：必须在持有 kmem.lock 时读取，否则可能读到并发修改中的不一致值
 */
int
kgetref(void *pa)
{
  int r;  // 临时变量，用于存放引用计数

  // 获取自旋锁，进入临界区
  // 防止在读取过程中，其他 CPU 同时修改这个页的引用计数
  acquire(&kmem.lock);

  // PA2IDX(pa) : 物理地址 → 页索引（右移 12 位）
  // pageref[索引] : 取出该物理页的引用计数
  // 赋值给变量 r
  r = pageref[PA2IDX(pa)];

  // 释放锁，退出临界区
  // 此时其他 CPU 可以继续修改引用计数
  release(&kmem.lock);

  // 返回读取到的引用计数
  return r;
}
```

为什么读取也要加锁？因为另一个 CPU 可能正好在做"读旧值→减 1→写回"这三步的中间，如果我们不加锁就去读，可能读到一个正在被修改的值。加锁保证我们读到的是一个完整的、稳定的计数。

同时在 `defs.h` 的 `// kalloc.c` 段加上声明：

```c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
void            kaddref(void *);
int             kgetref(void *);
```

### 6.5 完整 cow_copy 实现

现在所有前置条件都到位了：引用计数数组、`kgetref` 接口、分裂步骤的推导，以及单引用直接改标志的优化。可以写出完整代码：

```c
int
cow_copy(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;
  uint flags;
  char *mem;

  // 【前置检查】va 必须在合法范围内
  if(va >= MAXVA)
    return -1;

  // 【前置检查】必须能找到有效的、用户态可访问的 PTE
  pte = walk(pagetable, va, 0);
  if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
    return -1;

  // 【前置检查】必须确实是 COW 页，否则说明调用方判断错了
  if((*pte & PTE_COW) == 0)
    return -1;

  // PTE2PA(*pte) : 从页表项中提取物理地址
  // 原理：PTE 的低 10 位是标志位，高 54 位是物理页号（PPN）
  // 通过清除低 10 位并左移得到完整物理地址
  pa = PTE2PA(*pte);

  // PTE_FLAGS(*pte) : 从页表项中提取标志位
  // 原理：通过掩码 PTE_FLAGS_MASK（通常是 0x3FF）取出低 10 位
  // 包含 PTE_V, PTE_R, PTE_W, PTE_X, PTE_U, PTE_COW 等权限位
  flags = PTE_FLAGS(*pte);
    
  // 【标志位变换】分裂后这一页不再是共享页，要恢复可写：
  // 清掉 PTE_COW，置上 PTE_W，其他位（PTE_V、PTE_R、PTE_X、PTE_U）保持不变。
  flags = (flags & ~PTE_COW) | PTE_W;

  if(kgetref((void*)pa) == 1)
  {
    // 引用计数已经是 1，当前进程是唯一引用者，不需要复制。
    // 直接改标志，让当前进程独占原来的物理页。
    *pte = PA2PTE(pa) | flags;
  } 
  else 
  {
    // 还有别的引用者，必须分配新页、复制内容、改 PTE 指向新页。
    if((mem = kalloc()) == 0)
      return -1;
    memmove(mem, (char*)pa, PGSIZE);
    *pte = PA2PTE(mem) | flags;
    kfree((void*)pa); // 旧页引用计数 -1，当前进程放弃对旧页的引用
  }

  sfence_vma(); // 刷 TLB，让 CPU 不再用缓存里旧的页表项
  return 0;
}
```

同时在 `defs.h` 的 `// vm.c` 段加上声明：

```c
int             cow_copy(pagetable_t, uint64);
```

### 6.6 为什么标志位必须这样变换

`flags = (flags & ~PTE_COW) | PTE_W` 这一行改的是两件事：清掉 `PTE_COW`，置上 `PTE_W`，其他位全部保持原样。

为什么必须保持其他位原样？这一页在 COW 之前有自己的访问权限配置，比如代码段页带 `PTE_X`（可执行）、只读数据页不带 `PTE_W`（改 COW 之前就不可写）。这些属性在分裂前后都不应该改变，COW 只负责处理"能不能写"和"是不是共享"这两件事。如果粗暴地写成 `flags = PTE_V | PTE_R | PTE_W | PTE_U`，可能把 `PTE_X` 丢掉，让一个代码页分裂之后变成不可执行。

### 6.6 分裂后的状态变化图

以"物理页 A 被父子共享，父进程写 A 触发 COW"为例：

```
【分裂前】

  父进程 PTE (VA 0x1000)        子进程 PTE (VA 0x1000)
  pa=A, W=0, COW=1              pa=A, W=0, COW=1
         │                              │
         └──────────────┬───────────────┘
                        ▼
                  物理页 A (pageref=2)


【cow_copy(父进程页表, 0x1000) 之后】

  父进程 PTE (VA 0x1000)        子进程 PTE (VA 0x1000)
  pa=A', W=1, COW=0             pa=A, W=0, COW=1
         │                              │
         ▼                              ▼
  物理页 A' (pageref=1)           物理页 A (pageref=1)
  [复制自 A]                      [原内容]
```

`cow_copy` 只修改了调用方（这里是父进程）的 PTE 和引用计数，子进程那一侧 PTE 完全没动。子进程 PTE 依然 `PTE_COW = 1`、指向 A、`pageref = 1`。下次子进程自己写 0x1000 时也会触发一次 COW 缺页，进入 `cow_copy`——这时 `kgetref(A) == 1`，走 6.3 里的"直接改标志"分支，子进程独占 A。

------

## 七、改写 usertrap：接住 COW 写缺页

### 7.1 原 usertrap 遇到 scause=15 会怎么样

现在的 `usertrap`（在 `kernel/trap.c` 里，切到 `cow` 分支后是干净版本）大致是这个结构：

```c
void
usertrap(void)
{
  ...
  struct proc *p = myproc();
  p->trapframe->epc = r_sepc();

  if(r_scause() == 8){
    // 系统调用
    ...
    syscall();
  } else if((which_dev = devintr()) != 0){
    // 设备中断，ok
  } else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if(killed(p))
    exit(-1);

  if(which_dev == 2)
    yield();

  usertrapret();
}
```

当前，`scause == 15`（写缺页）既不等于 8 也不会被 `devintr` 吃掉，会走到最后的 `else` 分支，打印出错信息然后 `setkilled`——进程被杀。我们要在 `else` 之前多加一个分支：专门识别 COW 写缺页，走 `cow_copy`。

### 7.2 scause 和 stval 分别告诉我们什么

我们已经见过的两个 CSR：

- `scause`：陷入原因的编号。15 表示 "Store/AMO page fault"（写入或原子内存操作触发的缺页）。13 表示读缺页——但 COW 不影响读（我们清的是 `PTE_W`，读仍然允许），所以不用处理 13。
- `stval`：发生缺页时的那个虚拟地址。硬件把出错的地址放在这里给内核查。

要拿到出错地址就读 `r_stval()`。

### 7.3 新增分支的完整写法

把原来的 `if/else if/else` 改成：

```c
if(r_scause() == 8){
  // 系统调用
  ...
  syscall();
} else if((which_dev = devintr()) != 0){
  // 设备中断
} else if(r_scause() == 15){
  // 写缺页：可能是 COW，也可能是真正的只读违规。
  uint64 va = r_stval();
  pte_t *pte;
  if(va >= p->sz
     || (pte = walk(p->pagetable, va, 0)) == 0
     || (*pte & PTE_V) == 0
     || (*pte & PTE_U) == 0
     || (*pte & PTE_COW) == 0){
    // 不是 COW 场景，视作真正的访问违规。
    setkilled(p);
  } else if(cow_copy(p->pagetable, va) < 0){
    // 是 COW，但 kalloc 失败等原因导致分裂失败。
    setkilled(p);
  }
  // cow_copy 成功，什么都不用再做，usertrapret 会让 CPU 重试写指令。
} else {
  printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
  printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
  setkilled(p);
}
```

分支里的逻辑分三层：

**第一层**，合法性过滤。`va < p->sz` 保证地址在该进程已分配的用户地址空间内；`walk` 能找到；PTE 有效；PTE 对用户可访问；PTE 确实带 `PTE_COW`。任何一个不成立，就按"真正的访问违规"处理，`setkilled`。

**第二层**，调 `cow_copy` 真正执行分裂。失败也 `setkilled`。

**第三层**（隐含），`cow_copy` 成功后什么都不做。继续往下流到 `if(killed(p)) exit(-1);`——没有被 kill，所以继续；然后 `usertrapret()` 返回用户空间。CPU 重新执行刚才那条写指令，这次 PTE 已经是 `PTE_W = 1`，写入成功。

### 7.4 为什么 walk 返回后还要逐位检查

有人会想：`walk` 返回非 0 就说明 PTE 存在吧，直接看 `PTE_COW` 就行？

但 `walk` 的语义是"沿着三级页表走到 L0"，只要三级都建好了就会返回 L0 PTE 的指针——哪怕这条 PTE 现在 `PTE_V = 0`（无效）。我们在 Lab 3 任务三见过这件事。所以必须显式检查 `PTE_V`。

另外 `PTE_U = 0` 的 PTE 说明这是内核页，用户程序不该能访问。这种情况本身就是异常，也要 `setkilled`。

### 7.5 进入 cow_copy 的完整时序

```
用户程序执行 sd  x5, 0(x6)      (把 x5 寄存器写到 [x6] 指向的地址)
        │
        │ [x6] 这个地址所在的页 PTE_W=0、PTE_COW=1
        ▼
MMU 发现 PTE_W=0，硬件拒绝写操作
        │
        ▼
CPU 触发陷入：scause=15 (写缺页)、stval=[x6]、sepc=当前指令地址
        │
        ▼
跳转到 stvec 指向的 uservec，保存用户寄存器，进入内核栈
        │
        ▼
执行 usertrap()
        │
        │ r_scause() == 15 → 进入我们新加的分支
        ▼
读出 va = r_stval() = [x6]
walk 找到 PTE
检查 PTE_V、PTE_U、PTE_COW 都满足
        │
        ▼
调 cow_copy(p->pagetable, va):
  - 如果 pageref(pa) > 1: kalloc 新页、memmove、改 PTE、kfree 旧页
  - 如果 pageref(pa) == 1: 直接清 PTE_COW、置 PTE_W
  - sfence.vma 刷 TLB
        │
        ▼
usertrap() 返回 usertrapret() → trampoline → sret 回用户态
        │
        ▼
CPU 从 sepc 继续执行，也就是重新执行同一条 sd 指令
        │
        │ 这次 PTE_W=1，MMU 放行
        ▼
写入成功
```

------

## 八、改写 copyout：内核写用户页时也要处理 COW

### 8.1 为什么 copyout 必须自己处理

概览第七节里我们推过：`copyout` 是内核态代码，它的工作方式是拿用户页表 `walk` 出物理地址，然后直接 `memmove` 过去。MMU 对内核态的数据访问不会按照用户 PTE 的 `PTE_W` 拦截（MMU 拦截的是指令地址翻译时的权限，`memmove` 在内核用的是物理地址，根本不经过用户页表的权限检查）。

结果就是：COW 页在内核态 `copyout` 面前形同虚设。如果不处理，父子共享的页会被 `copyout` 静默改掉，另一个进程读到不该属于它的数据，COW 的独立性就崩了。

### 8.2 原 copyout 长什么样

```c
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if(va0 >= MAXVA)
      return -1;
    pte = walk(pagetable, va0, 0);
    if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 ||
       (*pte & PTE_W) == 0)
      return -1;
    pa0 = PTE2PA(*pte);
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
```

循环里每次处理一整页（或一页的剩余部分）：对齐到页首 `va0`，`walk` 拿 PTE，检查 `PTE_V/U/W` 都设好，取出物理地址 `pa0`，`memmove`。

问题出在那个检查：`(*pte & PTE_W) == 0` 就直接返回 -1。COW 页的 `PTE_W` 就是 0，`copyout` 现在会拒绝写一个它本应该写的用户缓冲区。这会破坏 `sysinfo` 等内核调用的语义。

### 8.3 改法：遇到 COW 页先分裂，然后重走一次

我们要在 `PTE_W == 0` 的那个检查里加一个分支：如果发现是 COW 页，先 `cow_copy` 分裂一次，再重新 `walk` 拿 PTE，继续。

```c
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
```

和原版对比，核心变化是：原来 `(*pte & PTE_W) == 0` 直接返回 -1，现在先看看是不是 COW 页。是就调 `cow_copy` 分裂、再 `walk` 一次拿新 PTE（因为 `cow_copy` 改过这条 PTE 的内容）；不是（真正只读）才返回 -1。

注意这里 `cow_copy` 成功之后必须**重新 `walk`** 获取新 PTE。这是因为 `cow_copy` 已经把 `pte` 指向的那个 PTE 的内容修改了——虽然 `pte` 这个指针的值还是那个 PTE 的内存地址没变（还在同一张 L0 页表的同一个槽位），但 PTE 里存的 `pa` 现在指向新物理页了，`PTE_W` 也变成 1 了。如果我们不重 walk、直接用旧的 `pa0 = PTE2PA(*pte)`，其实也能拿到新 `pa`（因为 `*pte` 是解引用，会读到最新内容）——但严谨起见，在 `cow_copy` 这种可能涉及复杂状态修改的函数调用之后，重走一遍 `walk` 更保险，也更容易维护。

### 8.4 copyin 不需要改

顺便说一下：xv6 里还有一个 `copyin`，从用户页读数据到内核。

`copyin` 只读不写，不会破坏 COW 页的内容，所以不用改。原始 `copyin` 里的权限检查走 `walkaddr` 路径，只看 `PTE_V` 和 `PTE_U`，不看 `PTE_W`，对只读的 COW 页也能正常工作。

------

## 九、完整执行路径回顾

到这里所有代码改动都完成了。我们把概览第八节的流程图按新写好的代码再走一遍，把"谁在什么文件里做什么"全部落实。

```
场景 1：父进程 fork 出子进程
──────────────────────────────

user fork()
     │
     ▼
sys_fork (sysproc.c)
     │
     ▼
fork() in proc.c
     │
     ├─ uvmcopy(p->pagetable, np->pagetable, p->sz)    ← 我们改过的版本
     │        │
     │        └─ 对每页：
     │              - 父 PTE：如果 PTE_W=1，清 PTE_W、置 PTE_COW
     │              - 子页表 mappages 到同一物理页（同 flags）
     │              - kaddref 把这一页 pageref += 1
     │
     └─ 父子进程都回到用户态


场景 2：父进程或子进程首次写共享页
──────────────────────────────────

user 程序: sd xN, 0(xM)
     │
     │ PTE_W=0 → MMU 拒绝
     ▼
CPU 触发 scause=15，stval=故障地址
     │
     ▼
usertrap() in trap.c    ← 我们改过的版本
     │
     ├─ r_scause() == 15 分支
     ├─ 读 stval
     ├─ walk 找 PTE
     ├─ 检查 PTE_V/U/COW
     │
     └─ cow_copy(p->pagetable, va)    ← 我们新实现的函数
              │
              ├─ 如果 kgetref(pa) == 1:
              │     直接改 PTE（清 COW、置 W）
              │
              └─ 否则:
                    kalloc 新页
                    memmove 旧内容到新页
                    改 PTE 指向新页、清 COW、置 W
                    kfree 旧页（pageref -= 1）
              最后 sfence_vma 刷 TLB
     │
     ▼
usertrapret → 返回用户态
     │
     ▼
CPU 重试 sd 指令，PTE_W=1，写入成功


场景 3：内核 copyout 向用户共享页写入
──────────────────────────────────────

sys_sysinfo 之类的系统调用，需要把内核数据 copyout 到用户地址
     │
     ▼
copyout() in vm.c    ← 我们改过的版本
     │
     ├─ walk 找 PTE
     ├─ 检查 PTE_V/U
     │
     ├─ 如果 PTE_W == 0 但 PTE_COW == 1：
     │     cow_copy(pagetable, va0)
     │     重新 walk 拿新 PTE
     │
     └─ memmove 把数据写到（新的）物理页


场景 4：父或子进程退出
──────────────────────

exit() in proc.c
     │
     ▼
proc_freepagetable → uvmunmap(..., do_free=1)
     │
     └─ 对每页：kfree(pa)    ← 我们改过的 kfree
            │
            └─ --pageref[PA2IDX(pa)]
                    │
                    ├─ 减完 > 0: 什么都不做（还有别的页表在用）
                    │
                    └─ 减完 == 0: memset 填垃圾 + 挂回空闲链表
```

这四个场景加起来，COW 机制的完整行为就闭合了。

------

## 十、编译和验证

### 10.1 编译

修改完以上所有文件后：

```bash
cd ~/xv6-labs-2024
make qemu
```

如果有编译错误，常见几类：

**错 1**：`implicit declaration of function 'kaddref'` 或 `'cow_copy'`。
原因：忘了在 `defs.h` 里加声明。回第四节和第六节的 `defs.h` 改动，补上声明。

**错 2**：`undefined reference to 'kaddref'` 或 `'cow_copy'`。
原因：函数定义漏了（可能只在 `defs.h` 里声明了，`kalloc.c` 或 `vm.c` 里没写函数体），或者拼错了函数名。

**错 3**：`use of undeclared identifier 'PTE_COW'`。
原因：`riscv.h` 里的 `#define PTE_COW` 没加成。

**错 4**：在 `vm.c` 的某个修改里漏了 `#include` 了什么——这里一般不会发生，因为所有要用的都已经通过原有 include 链引入。

### 10.2 运行 cowtest

编译通过、`make qemu` 进入 shell 后：

```
$ cowtest
simple: ok
simple: ok
three: ok
three: ok
three: ok
file: ok
forkfork: ok
ALL COW TESTS PASSED
```

如果某项失败：

- **`simple` 失败，报 `fork() failed`**：通常说明 `uvmcopy` 还是在走老逻辑（可能没真的改，或者 `kalloc` 被意外调用）。对照第五节的代码检查。
- **`simple` 通过但 `three` 失败，报某些进程被 kill**：多半是 `usertrap` 分支没进 `cow_copy` 就 `setkilled` 了。用 `printf` 在 `usertrap` 的 COW 分支开头打出 `pid, va, pte flags` 看看。
- **`file` 失败**：这项测试涉及文件读写进入内核 `copyout`，失败说明 `copyout` 没正确处理 COW。回第八节检查。
- **`forkfork` 失败，物理内存耗尽或 panic**：多半是引用计数的某处没配平——比如 `uvmcopy` 里 `kaddref` 漏了、或者 `kfree` 减到了负数。可以用 `printf` 在 `kfree` 里打出 `pa, pageref` 值，看哪页的计数异常。

### 10.3 跑完整回归

确认 `cowtest` 通过后，还要跑 `usertests -q`，确保没有破坏 xv6 其他功能：

```
$ usertests -q
...
ALL TESTS PASSED
```

这一项很容易被忽略。常见会踩到的坑：

- **`copyout` 改坏了**：导致带系统调用传参的测试出错。
- **`kfree` 的临界区分拆不对**：导致 xv6 在 `scheduler` 里死锁或 panic。
- **`kalloc` 返回页时计数没置 1**：导致后面 `kfree` 减到 -1，后续的 `kalloc` 又分出去同一页，数据错乱。

### 10.4 提交

两个测试都通过后，按 xv6-labs-2024 惯例：

```bash
echo "实际花费的小时数" > time.txt
git add -A
git commit -m "Lab 5 COW fork done"
```

到这里 Lab 5 任务一就完成了。

------

## 十一、改动清单一览

| 文件              | 改动内容                                                     |
| ----------------- | ------------------------------------------------------------ |
| `kernel/riscv.h`  | 新定义 `PTE_COW (1L << 8)`                                   |
| `kernel/kalloc.c` | 新增 `NPAGES`、`PA2IDX` 宏和 `pageref[]` 数组；新增 `kaddref`、`kgetref`；改写 `kinit`（预置计数为 1）、`kfree`（先减 1，归零才归还）、`kalloc`（摘链表时把计数置 1） |
| `kernel/vm.c`     | 改写 `uvmcopy`（共享物理页、处理 PTE_W/PTE_COW、调 kaddref）；新增 `cow_copy`（分裂逻辑，含引用计数==1 时的直接改标志优化）；改写 `copyout`（遇 COW 页先分裂再写） |
| `kernel/trap.c`   | 在 `usertrap` 里新增 `r_scause() == 15` 的分支，识别 COW 缺页并调 `cow_copy`；否则 `setkilled` |
| `kernel/defs.h`   | 补充 `kaddref`、`kgetref`、`cow_copy` 三个函数声明           |

所有改动总计新增大约 80 行代码，修改大约 40 行——比 Lab 3 任务四的超级页小不少，但这五处改动彼此紧密依赖，哪一处漏了整个机制就跑不起来。下一讲我们进入 Lab 6（Multithreading）。

# 拓展思考1：为什么内核函数收到非法参数不返回 -1，而是直接 `panic`

------

>读完文章，再看一眼 `kaddref` 开头的那段检查：
>
>```c
>if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
>    panic("kaddref");
>```
>
>我们整个 Lab 2 学的系统调用，出错都是返回 -1，让调用方决定怎么处理。这里却直接 `panic`，让整个系统崩溃。
>
>两个问题留给你思考：
>
>1. 为什么 `kaddref` 收到非法参数时，不能像系统调用出错那样返回 -1，而必须让整个系统停下来？
>2. `panic` 到底做了什么操作，为什么它被设计成"一旦调用，系统就彻底停止"？

### 一、先从我们熟悉的情况出发：用户态函数为什么能返回 -1

在 Lab 1 和 Lab 2 里，我们写过不少用户程序。`open` 打不开文件，返回 -1；`fork` 物理内存不够，返回 -1；`write` 写一半磁盘满了，返回负数。我们的程序拿到这个返回值，决定是重试、还是打印错误信息、还是退出。

这一切能正常工作，有一个前提我们平时不会注意到：

**当函数返回 -1 时，调用方仍然处于一个完整、可信的状态，仍然有能力做出下一步决定。**

`open` 失败了，进程的地址空间没被破坏，进程表里这个进程的状态没变，所有东西都还在。所以调用方能安全地继续运行，处理这个错误。

------

### 二、现在把这个前提放到内核里，看看它还成立吗

`kaddref` 是内核函数，专门负责给一块物理页的引用计数加一。它做的参数检查是：如果传进来的物理地址不是页对齐的，或者落在内核代码段里，或者超出了物理内存的范围——就触发 panic。

我们来问：**这样一个非法地址，是从哪里来的？**

不是从用户程序传来的。用户程序直接传不进来——用户程序发系统调用，内核收到的是用户的虚拟地址，内核会自己把它翻译成物理地址。物理地址是内核自己算出来的。

所以如果 `kaddref` 收到了一个非法的物理地址，意味着：

**是内核本身的某处代码，算出了一个不对的地址，并且把它传了过来。**

这说明的不是"某个外部请求失败了"，而是"内核自己的运算逻辑出错了"。

------

### 三、内核运算逻辑出错，意味着什么

我们在 Lab 3 和 Lab 5 里构建的这套机制：物理页的分配、引用计数、页表映射——这些数据结构之间有严格的一致性要求。

举一个具体的例子。`uvmcopy` 把父进程的某个物理页共享给子进程时，正确的操作是：

```
① 父子两张页表都指向同一块物理页
② 这块物理页的引用计数变成 2
```

①和②必须同时成立，缺一不可。如果①发生了但②没发生（也就是地址算错了，`kaddref` 没能正确执行），那么后面 `kfree` 减引用计数时就会减到 0，然后把这块物理页归还到空闲链表——但这时父进程的页表里还有指向它的 PTE，这块页随时可能被 `kalloc` 分出去给另一个进程。

父进程以为那里还有自己的数据，另一个进程以为那是自己的新页——同一块物理内存，两个进程都认为属于自己。

这不是"一次系统调用失败了"。这是内核的核心数据结构已经不自洽了。

------

### 四、数据结构不自洽的时候，返回 -1 有意义吗

如果 `kaddref` 收到非法地址时不 panic，而是返回 -1，调用方（`uvmcopy`）拿到 -1，能做什么？

调用方能做的，无非是：本次 `fork` 失败，返回错误给用户程序。

但这并没有解决任何问题。错误已经发生了——"内核自己的某处算出了错误地址"这件事是真实发生过的。这说明：

- 要么是地址计算逻辑本身有 bug
- 要么是某个数据结构在更早的时刻已经被写坏了，这次只是读出了坏的值

不管是哪种，这套内核代码在当前状态下已经不可信了。返回 -1 让系统继续运行，不过是让这套不可信的代码再多运行一会儿，在什么时候爆出下一个更难定位的问题。

**返回 -1 只能传递"出错了"这个信号，它无法修复导致出错的根本原因。**

------

### 五、那停下来能解决什么问题

`panic` 本身当然也修复不了 bug。但它做了另一件重要的事：

**它在距离错误根源最近的地方、在数据结构还没有被进一步污染之前，留下了一个清晰的定位信号，然后立刻停止一切操作。**

"在距离根源最近的地方"很关键。如果不在这里 panic，而是返回 -1 层层上传，错误最终表现出来可能是几分钟后某个完全不相关的用户程序崩溃，或者文件系统出现数据损坏——那时候能看到的现象和真正的原因之间已经隔了很多层，几乎不可能找回来。

"立刻停止一切操作"也很关键。内核管理着所有进程的内存、所有文件系统的写入。一旦内核的核心数据结构开始出现不一致，继续运行的每一步操作都可能把不一致扩散到更多地方：

- 被错误计数的物理页可能被分给多个进程，各自以为拥有独立的内存，实际上互相覆盖
- 页表里的错误映射可能让一个进程读到另一个进程的数据
- 文件系统的元数据如果被错误修改，磁盘上的数据可能再也无法正确读回来

这些后果不是"某一个进程出错了"，而是整个系统的可信度都被破坏了。既然如此，继续运行只会让损失更大。

------

### 六、为什么是"整个系统停止"，而不是"只停这一个进程"

这是 panic 和普通进程 kill 的本质区别。

当一个用户进程发生异常（比如访问了没有映射的虚拟地址），内核会 kill 这个进程，因为出问题的是进程自己——内核的数据结构还是好的，其他进程不受影响。

但 `kaddref` 里发现的非法地址，问题出在内核自己的逻辑里。内核不是某一个进程——它是所有进程共享的。内核的数据结构出问题，意味着所有进程都处在一个不可信的运行环境里。

这时"只停一个进程"不解决问题，因为出问题的不是进程，是内核本身。唯一诚实的做法是：承认当前内核状态已经不可信，停下来，让开发者重启并修复。

------

### 七、panic 做了什么，以及为什么必须这样做

现在知道了 panic 的触发时机，还有一件事没搞清楚：panic 被调用之后，它具体执行了哪些操作？为什么这些操作是必要的？

我们已经知道内核有多个地方在并发运行——Lab 5 的引用计数就因此需要 `kmem.lock`。

我们也知道 xv6 的输出最终走的是串口驱动，多个 CPU 同时写同一个输出设备，字符会互相交错乱掉，**所以内核的 `printf` 本身也有一把锁保护并发输出**。

带着这些已知信息，来推导 panic 每一步操作的必要性。

------

**第一步：panic 要做的最基本的事，是把出错信息打印出来。**

但这里立刻出现一个问题。

我们知道 panic 是在内核运行过程中**突然被调用**的。那一刻，当前 CPU 正在执行某段内核代码，**很可能已经持有某把自旋锁——比如正处于 `kmem.lock` 锁住的临界区里**，引用计数还没改完，panic 就被触发了。

如果 panic 要打印信息，而 `printf` 需要先获取输出锁，问题就来了：**如果这把输出锁恰好就是当前 CPU 已经持有的那把锁，或者当前 CPU 持有的锁会和输出锁形成嵌套，当前 CPU 再去请求锁就会永远等待自己释放——直接死锁，什么信息都打不出来。**

**所以 panic 必须在打印之前，先强制关闭输出的锁机制**，**不再走正常的加锁路径**，**直接写设备。**

这样不管当前持有什么锁，都能把信息打出来。

------

**第二步：打印出 `panic:` 加上调用方传入的字符串。**

这一步本身没有任何疑问——不知道在哪里出的错，就没有办法修复。

------

**第三步：问题来了——panic 打印完信息之后，其他 CPU 还在跑。**

我们知道 xv6 运行在多核环境下。当前 CPU 触发了 panic，但其他 CPU 可能正在正常执行调度、系统调用、中断处理，并且随时可能触发输出。

如果其他 CPU 继续向屏幕输出内容，panic 那条信息就会被后来的内容淹没，开发者看到的是一屏乱码，完全看不清 panic 发生在哪里。

解决方法是：**设置一个全局标志，表示"系统已经崩溃"。**

**其他 CPU 的输出代码在写屏幕之前会检查这个标志，一旦发现系统已经 panic，就不再输出任何内容。**

**这样那条 panic 信息会一直留在屏幕上，保持可读。**

------

**第四步：当前 CPU 接下来应该做什么？**

正常的内核执行流是：做完一件事，返回，继续执行下一件事。但现在内核的内部状态已经出了问题——panic 正是因为发现"不该发生的事情发生了"才被触发的。

如果 panic 打印完信息后正常返回，调用 panic 的那段代码会继续往下跑。但那段代码所在的环境现在是不可信的——也许物理页的引用计数已经错了，也许某个数据结构已经不一致了。继续执行只会在一个已经损坏的状态上叠加更多操作，离出错的根源越来越远，定位难度只会越来越高。

所以 panic 在打印完信息之后，**让当前 CPU 进入一个永远不会退出的死循环**。**不再调度进程，不再响应中断，**就停在那里

**等待开发者接上调试器查看此刻的调用栈和内存状态**，或者直接重启系统去修复代码。

------

把这四步串起来，panic 的逻辑就是一条连贯的推导：

```
需要打印信息
    → 但可能已经持有锁，加锁会死锁
    → 所以先关掉输出锁机制

打印完信息
    → 但其他 CPU 还在跑，会把信息覆盖掉
    → 所以设全局标志，阻止其他 CPU 继续输出

信息留住了
    → 但当前 CPU 不能继续执行，内核状态已经不可信
    → 所以进入死循环，冻结在出错那一刻
```

每一步都不是拍脑袋定的，而是在"必须打印信息、必须让信息可见、必须停止继续破坏"这三个约束下，唯一合理的选择。

------

### 八、整条推导链的总结

```
用户态函数返回 -1：
    可行，因为调用方状态完整可信，能处理错误

                ↓

内核函数收到非法参数意味着：
    不是外部请求失败，而是内核自己的逻辑出了错

                ↓

内核逻辑出错的后果是：
    核心数据结构（物理页引用计数、页表、进程表）
    可能已经不自洽

                ↓

返回 -1 让系统继续运行的代价是：
    在一套不可信的数据结构上继续操作，
    把不一致扩散到更多地方，
    同时丢失了最接近根源的定位信息

                ↓

panic 的选择是：
    在错误刚刚暴露的地方，立刻停下，
    留下清晰信号，
    阻止不一致继续扩散，
    让开发者找到并修复真正的原因
```

panic 不是在解决 bug，它是在拒绝让一个已经有 bug 的内核继续危害系统的其他部分。

# 拓展思考2：内核进程

### 一、出发点：内核是代码，不是进程

在讲进程之前，必须先把一件事说清楚，因为后面所有内容都建立在这个前提上。

我们已经知道 xv6 是宏内核，整个内核共用一套内核页表，内核代码和数据都映射在这张页表里。

但"内核"到底是什么？

内核是一段始终存在于内存里的**代码**。它没有自己的 pid，没有自己的进程控制块，也不会被任何人调度。它只是一段程序，等着被调用。

内核代码被调用的时机只有两种：

**第一种：** 某个用户进程发了系统调用或触发了 trap，CPU 从用户态陷入内核态。这时内核代码在**这个进程的内核栈**上执行，做完之后还给这个进程。内核此刻是被这个进程借用的，身份仍然属于这个进程，不是一个独立的执行主体。

**第二种：** 没有任何进程需要运行，CPU 在调度器的循环里空转，等待下一个中断唤醒某个进程。这时内核代码在运行，但它不属于任何进程。

这两种情形加起来，内核代码的全部运行场景就是：**要么替某个进程做事，要么在等待进程**。内核从来不是独立存在的执行实体。

这个前提建立好了，才能开始讲进程是什么。

------

### 二、进程是什么

既然内核不是进程，那进程是什么？

进程是内核**管理的执行单元**。它有自己的用户地址空间、自己的寄存器状态、自己的文件描述符表、自己的运行历史。进程是内核服务的对象——内核那两种运行场景，本质上都是围绕进程转的：要么在执行进程发来的请求，要么在等下一个进程需要服务。

内核（也就是那段代码）需要记录所有它正在管理的进程的信息，这就产生了第一个具体的问题：**用什么数据结构来表示一个进程，又存在哪里？**

------

### 三、内核怎么记录和管理多个进程

我们在 Lab 2 的 `trace` 任务里已经接触过 `struct proc`。它是内核为每个进程维护的信息容器，里面存着这个进程的 pid、运行状态、用户页表、内核栈地址、寄存器上下文等一切内核需要管理的数据。

注意这里的主语：是**内核**在维护这个结构，而不是进程自己维护自己。进程不知道 `struct proc` 的存在，`struct proc` 活在内核的数据区里，是内核用来追踪进程的账本。

内核需要同时管理多个进程，所以需要多个 `struct proc`。存放它们最直接的办法是开一个全局数组：

```c
#define NPROC 64

struct proc proc[NPROC];
```

这个数组在内核启动时就存在于内存里，不需要动态分配。xv6 的策略是把进程数量的上限在编译时写死为 64——这样内核代码自身就不需要一套动态内存管理机制来管理这张表。代价是最多只能同时存在 64 个进程。

**但此刻要紧扣第一节的前提**：这个数组是内核的数据，是内核这段代码维护的全局账本，和"内核是不是进程"是两回事。内核通过这张表知道"现在有哪些进程、各自状态如何"，但内核本身不占任何一个槽位。

------

每个槽位需要告诉内核自己当前是什么状态。`struct proc` 里的 `state` 字段负责这件事：

```
UNUSED    ── 空闲，没有进程占用这个槽位
USED      ── 正在被分配，还没准备好
RUNNABLE  ── 准备好了，等待被 CPU 选中执行
RUNNING   ── 当前正在某个 CPU 上执行
SLEEPING  ── 在等待某件事发生（比如磁盘读完、管道有数据）
ZOMBIE    ── 进程已退出，等待父进程来收尸
```

一个槽位从 `UNUSED` 开始，进程创建时被占用，进程退出后回到 `UNUSED`，等待下一个进程复用。

------

### 四、一个新进程是怎么被造出来的

知道了进程表是什么，下一个问题是：**这张表里的进程条目，究竟是怎么被填进去的？**

我们已经在 Lab 1 和 Lab 2 里用过 `fork()`。从用户程序的角度看，`fork()` 的行为是：调用一次，返回两次——父进程里返回子进程的 pid，子进程里返回 0。子进程从 `fork()` 返回之后，就像是父进程的一份拷贝，从同一行代码继续往下跑。

我们也用过 `exec()`。`exec()` 的行为是：调用之后，当前进程的用户地址空间被替换成新程序的内容，从新程序的入口开始执行。`exec()` 不创建新进程，它只是把当前进程"换一套衣服"。

这两个系统调用合在一起，构成了 xv6 里创建新进程的标准模式：

```
父进程
  │
  │ fork()
  ├──────────────────────┐
  │                      │
  │ 父进程继续           子进程（fork 返回 0）
                         │
                         │ exec("/some/program")
                         │
                         └── 子进程变成新程序开始运行
```

shell 里运行每一个命令，走的都是这条路：shell 先 `fork()` 出一个子进程，子进程再 `exec()` 把自己替换成你要运行的那个程序。

但这里有一个我们一直没有深入的问题：**`fork()` 在内核里实际上做了什么？**

从用户程序的视角，`fork()` 只是一个系统调用——发出去，收到返回值。但内核收到这个请求之后，必须真正地在 `proc[]` 数组里找到一个空槽位，把它初始化成一个完整的进程，让调度器之后能选中它运行。

这就产生了下一个具体的问题：**在 `proc[]` 里造出一个可运行的进程，内核需要做哪些事？**

------

最少需要这几件事：

- 找到一个 `UNUSED` 的槽位
- 给它分配一个 pid
- 分配一个 **trapframe 页**——用来在用户态和内核态切换时保存和恢复寄存器（我们在 Lab 4 里已经详细看过 trapframe 的作用）
- 创建一张空的用户页表
- 准备好这个进程的**内核态寄存器上下文**，让之后第一次调度它时知道从哪里开始执行

这套流程封装在 `allocproc()` 里。每次创建新进程，不管是系统启动时的第一个，还是后续 `fork()` 出来的子进程，都要先经过 `allocproc()`。

`fork()` 调用 `allocproc()` 拿到一个初始化好的空槽位之后，再把父进程的用户地址空间、文件描述符表等内容复制进去，最后把状态改成 `RUNNABLE`。子进程从 `fork()` 返回之后看起来像父进程的拷贝，正是因为这些复制发生在 `allocproc()` 之后。

`allocproc()` 里有一行值得单独说，但在解释它之前，需要先把一件事搞清楚：**调度器是怎么把 CPU 交给一个进程的。**

我们已经知道调度器用 `swtch()` 完成切换：

```c
swtch(&c->context, &p->context);
```

`swtch()` 做的事情只有两件：把当前寄存器状态存进 `c->context`，然后把 `p->context` 里保存的寄存器值恢复进 CPU。

在解释 `swtch()` 之前，需要先把"寄存器"这件事在 CPU 层面说清楚。

我们在 Lab 4 的 trap 机制里已经接触过寄存器。RISC-V 的 CPU 芯片内部有一组寄存器，包括通用寄存器（`ra`、`sp`、`s0` 到 `s11` 等）和程序计数器 `pc`。这些寄存器是 CPU 内部真实存在的存储单元，CPU 在执行任何一行代码时，用到的所有"当前值"都活在这里。

关键在于：**寄存器只有一组，但 CPU 上可以运行多个进程。** 调度器切换进程时，旧进程正在用的寄存器值必须先找个地方存起来，等下次再轮到它时再恢复回去——否则寄存器被新进程覆盖，旧进程的执行状态就永久丢失了。

>  **"把当前寄存器状态存进 `c->context`"** 的意思就是：
>
> 调度器此刻正在 CPU 上运行，CPU 的寄存器里装的是调度器自己的执行状态（它的栈指针、它的返回地址、它的局部变量等）。
>
> `swtch()` 把这些值从 CPU 的寄存器里读出来，写入内存里的 `c->context` 结构体，保存起来。

>  **"把 `p->context` 里保存的寄存器值恢复进 CPU"** 的意思是：从内存里的 `p->context` 结构体里把之前存的那些值读出来，逐个写回 CPU 的寄存器。写完之后，CPU 的寄存器里装的就不再是调度器的状态，而是进程 p 上次被切走时的状态了。

那 `p->context` 里的值最初从哪里来？有两种情况：

**第一种：** 进程 p 以前运行过，上次是被 `swtch()` 切走的——那次切走时，`swtch()` 把当时 p 的寄存器状态存进了 `p->context`。这次恢复，就是把那份状态还回来，p 从上次暂停的地方无感知地继续。

**第二种：** 进程 p 是刚创建的，从来没运行过，`p->context` 是空的——这正是 `allocproc()` 必须手动填它的原因，后面会讲。

------

恢复完寄存器之后，`swtch()` 执行 `ret` 指令结束自己。`ret` 在 RISC-V 里的含义是：跳到 `ra` 寄存器当前指向的地址继续执行。而 `ra` 的值刚才已经被 `swtch()` 从 `p->context` 里恢复进来了——CPU 就跳到那个地址，开始执行进程 p 的代码。

整个过程：

```
调度器在 CPU 上运行
CPU 寄存器里装的是调度器的状态
    │
    │ swtch(&c->context, &p->context)
    │
    ├─ 第一步：把 CPU 寄存器里的值存进 c->context（保存调度器状态）
    │
    └─ 第二步：把 p->context 里的值写回 CPU 寄存器（恢复进程 p 的状态）
              │
              │ ret 指令：跳到 ra 寄存器指向的地址
              ▼
         进程 p 从上次暂停的地方继续执行
         （CPU 寄存器里现在全是进程 p 的状态）
```

对于一个已经运行过的进程，`p->context.ra` 是它上次被切走时存下来的返回地址，恢复后 `ret` 就跳回那里，天衣无缝。

但对于一个从来没运行过的新进程，`p->context` 是空的——`ret` 会跳到地址 0，直接崩溃。所以 `allocproc()` 必须手动把 `p->context` 填成一个"假的历史现场"，这就是那两行代码的来历：

```c
p->context.ra = (uint64)forkret;
p->context.sp = p->kstack + PGSIZE;
```

恢复完成后，`swtch()` 执行 `ret` 指令返回——而 `ret` 在 RISC-V 里的含义是"跳到 `ra` 寄存器指向的地址继续执行"。

对于一个**已经运行过**的进程，`p->context` 里的 `ra` 是它上次被切走时保存下来的返回地址，`swtch()` 恢复后就回到它上次暂停的地方，进程无感知地继续跑。

但对于一个**从来没运行过**的新进程，`p->context` 是空的，里面什么都没有——`swtch()` 恢复完会跳到哪里？

这就是 `allocproc()` 里这两行的作用：

```c
p->context.ra = (uint64)forkret;
p->context.sp = p->kstack + PGSIZE;
```

**它们是在手工伪造一个"假的历史现场"。** 让调度器第一次用 `swtch()` 切换到这个进程时，看起来好像这个进程之前在 `forkret` 里被切走的——`swtch()` 恢复 `ra`，执行 `ret`，CPU 就跳进了 `forkret`。

`sp` 被设成内核栈顶 `p->kstack + PGSIZE`，是因为 `forkret` 是内核函数，执行过程中需要用内核栈，栈指针必须指向一个合法的位置，否则函数调用就会写到随机内存里。

------

`forkret` 本身做的事很简单：释放 `allocproc()` 里拿的那把进程锁，然后直接调用 `usertrapret()`。

`usertrapret()` 我们在 Lab 4 里已经完整走过：它负责把 trapframe 里保存的用户态寄存器恢复进 CPU，然后执行 `sret` 指令，CPU 特权级从内核态切回用户态，程序计数器跳到 trapframe 里 `epc` 字段记录的地址——也就是这个进程在用户态应该从哪里开始执行。

所以整条路径是：

```
调度器 swtch() 恢复 p->context
    │
    │ ra = forkret，ret 指令跳过去
    ▼
forkret()
    │
    │ 释放进程锁，调用 usertrapret()
    ▼
usertrapret()
    │
    │ 恢复 trapframe 里的用户寄存器
    │ sret 指令，跳到 trapframe->epc
    ▼
用户态：从 epc 指向的地址开始执行
```

`allocproc()` 只负责搭好这条路的入口——把 `ra` 设成 `forkret`，把 `sp` 指向内核栈顶。至于 `trapframe->epc` 应该是什么（也就是用户态从哪里开始跑），那是 `allocproc()` 的调用方决定的：`fork()` 会把父进程的 `epc` 复制过来，让子进程从 `fork()` 返回的那行代码继续；`userinit()` 会把 `epc` 设成 0，让第一个进程从地址 0 开始执行 `initcode`。

`allocproc()` 返回后，进程的用户地址空间还是空的，没有任何可执行的代码。调用方需要继续往里放程序，把 `trapframe->epc` 设好，然后把状态改成 `RUNNABLE`，内核才能去调度它。

------

这里出现了一个还没解释清楚的词：**CPU**。

xv6 运行在多核环境下，可以有多个 CPU 同时工作。内核同样用一张表记录每个 CPU 的状态：

```c
struct cpu cpus[NCPU];
```

同样，这是**内核维护的关于 CPU 的账本**，不是什么新的执行主体——内核本身还是那段代码，它现在同时有一张进程表和一张 CPU 表需要管理。

`struct cpu` 里最关键的字段是：

```c
struct proc *proc;   // 这个 CPU 当前正在运行哪个进程
```

一个 CPU 在任何时刻只能运行一个进程。`c->proc` 为 0 时，说明这个 CPU 当前不在任何进程的上下文里——正是我们在第一节说的第二种情形：内核代码在运行，但它不属于任何进程。

------

### 五、谁来决定哪个进程什么时候运行

现在有了进程表和 CPU 表，但 `proc[]` 里 `RUNNABLE` 的进程不会自动跑起来，需要有人把它们分配给空闲的 CPU。

这件事由调度器完成。`main.c` 里，所有初始化完成之后，最后一行是：

```c
scheduler();
```

**每个 CPU** 都会走到这里，然后就永远不返回了。`scheduler()` 是一个无限循环：

```c
for(;;) {
    扫描 proc[] 数组
    找到一个 state == RUNNABLE 的进程 p
    把 p->state 改为 RUNNING
    把 c->proc 设为 p
    swtch(&c->context, &p->context)   ← CPU 在这里跳进进程
    // 进程把 CPU 还回来后，从这里继续
    c->proc = 0;
}
```

`swtch()` 是完成切换的函数。它把当前（调度器）的寄存器状态保存到 `c->context`，然后把目标进程 `p->context` 里之前保存的寄存器恢复进 CPU——CPU 就在那一刻跳进了这个进程的代码流。

这里再次要扣紧第一节的前提：**调度器本身是内核代码，它运行时不属于任何进程**。`swtch()` 之前，`c->proc` 是 0；`swtch()` 之后，`c->proc` 变成了被选中的进程。进程把 CPU 还回来之后，`c->proc` 再次变成 0，调度器回到循环，继续找下一个。

进程在运行过程中，遇到需要等待的事情（读磁盘、等管道数据），会把自己状态改为 `SLEEPING`，主动把 CPU 还给调度器。调度器收回后继续扫描：

```
调度器（内核代码，不属于任何进程）
    │
    │ 找到 RUNNABLE 的进程 p，c->proc = p
    ▼
  swtch → CPU 跳进进程 p
              │
              ├─ 正常执行用户代码
              │
              └─ 需要等待事件
                    │
                    改 SLEEPING，swtch 还给调度器
                    c->proc = 0
    │
    │ 调度器重新扫描，找下一个 RUNNABLE
    ▼
  ...
```

------

### 六、第一个进程从哪来

现在出现了一个矛盾。

`fork()` 需要在一个已有的进程里调用，复制出子进程。但系统刚启动时，`proc[]` 里 64 个槽位全是 `UNUSED`，没有任何进程。`fork()` 没有可以调用它的主体。

这正是宏内核设计里一个绕不开的引导问题：进程要靠 `fork` 创建，`fork` 要有进程才能调用，第一个进程从哪来？

答案是：**内核代码（不是任何进程）直接手工把 `proc[]` 里第一个槽位填好，强行造出一个合法的进程。**

这件事由 `main.c` 里的 `userinit()` 完成。它做了这几件事：

**第一步：** 调用 `allocproc()`，找第一个 `UNUSED` 槽位，分配 pid、trapframe、用户页表，设好 `context.ra = forkret`。

**第二步：** 把一段极短的机器码写入这个进程的用户地址空间：

```c
uchar initcode[] = {
  0x17, 0x05, 0x00, 0x00, ...
};
```

这段机器码的唯一工作是发起 `exec("/init")` 系统调用。它是 xv6 里唯一一段以字节数组形式直接嵌在内核代码里的用户态程序。

**第三步：** 把 `trapframe->epc` 设为 0，让这个进程返回用户态后从地址 0 开始执行，正好是刚才写入的机器码。

**第四步：** 把状态改为 `RUNNABLE`，让调度器能看到它。

`userinit()` 返回后，`main()` 的最后一行 `scheduler()` 开始运行。调度器扫描 `proc[]`，选中这个唯一的 `RUNNABLE` 进程，`swtch()` 把 CPU 交给它，CPU 从 `forkret` 出发，走到 `usertrapret`，返回用户态，从地址 0 执行 `initcode`，发起 `exec("/init")`。

从这里开始，链条就接上了：

```
userinit() ← 内核代码直接手工造出第一个进程（PID=1）
    │
    └─ exec("/init") → 变成 init 程序
          │
          └─ fork() + exec("/sh") → shell
                │
                └─ 你运行的每个命令 → fork() + exec()
```

`userinit()` 只在启动时运行一次。此后所有进程都通过 `fork()` 诞生，没有例外。内核代码只是在一开始解决了那个"先有鸡还是先有蛋"的引导问题，之后就退到幕后，只在进程需要服务时出现。

### 七、xv6 的设计在 Linux 里会遇到什么新问题

到这里，xv6 的进程模型已经完整了：内核是代码，不是进程；`proc[]` 里的 64 个槽位全部是用户进程；内核代码要么替用户进程做事，要么在调度器里等待。

xv6 能用这套简单的模型，是因为它只需要支持一件事：运行用户程序，响应用户程序的请求。

Linux 在这个基础上多出了一类需求，这套模型就不够用了。

------

**xv6 里，内核只在用户进程有需求时才会被调用。** 用户程序 `read` 磁盘，内核去读；用户程序 `fork`，内核去复制页表。没有用户程序提请求，内核就在调度器里空转等着。

但 Linux 里有一批任务，**不是任何用户程序发出请求的结果，而是内核自己需要定期去做的事情**。比如：

- 物理内存不足时，内核需要主动把最近没人用的页换到磁盘上，腾出空间——这件事没有用户程序会去请求，是内核自己要做的。
- 网络数据到来时，有时候工作量太大，中断处理程序来不及处理完，需要有人在中断返回之后继续把剩下的包处理掉。
- 文件系统的脏数据需要定期刷到磁盘，不能总等用户程序主动触发。

这些任务有一个共同点：**它们需要长期运行在后台，不能绑定在某个具体的用户进程上。** 用户进程随时可能退出，但这些任务不能跟着一起消失。

在 xv6 的模型里，这类任务无处安放。内核代码要么附着在某个用户进程上运行，要么在调度器里等待——没有一个可以让这类任务独立长期运行的载体。

------

**Linux 的解决方案是引入内核线程。**

内核线程本质上是 Linux 进程表里的一个条目，和普通用户进程的条目放在一起。区别只有一点：**内核线程没有用户地址空间，永远运行在内核态，永远不会返回用户态。**

Linux 用 `task_struct`（对应 xv6 的 `struct proc`）来描述进程表里的每一个条目。对内核线程来说，`task_struct` 里的 `mm`（内存描述符，记录用户地址空间）字段是 `NULL`——内核调度器看到 `mm == NULL`，就知道这是一个内核线程，切换过去时不需要切换用户页表。

你在 Linux 上运行 `ps aux` 能看到类似这样的输出：

```
root         2  0.0  0.0      0     0 ?  S  [kthreadd]
root         3  0.0  0.0      0     0 ?  I< [rcu_gp]
root        10  0.0  0.0      0     0 ?  S  [ksoftirqd/0]
root        11  0.0  0.0      0     0 ?  I  [rcu_sched]
```

名字带方括号的那些都是内核线程。`kthreadd` 是 PID 2，专门负责创建其他内核线程。`ksoftirqd` 负责处理软中断积压。它们有 pid，在进程表里有槽位，但 VSZ（虚拟内存大小）全是 0——因为没有用户地址空间。

------

**Linux 进程表的管理方式也和 xv6 不同。**

xv6 用一个固定大小为 64 的全局数组 `struct proc proc[NPROC]`，在编译时写死上限，启动时就全部存在于内存里。

Linux 没有这个固定数组。每个进程的 `task_struct` 在进程创建时动态分配，进程退出时释放。Linux 用一张**双向链表**把所有活着的 `task_struct` 串在一起，同时维护一个哈希表支持按 pid 快速查找。这样 Linux 支持的最大进程数不是编译时写死的，而是由物理内存大小决定的——内存够大，进程就能开更多。

这个设计的代价是实现复杂度更高：需要动态内存分配、需要维护链表和哈希表的一致性、并发访问时需要更细粒度的锁。xv6 的固定数组换来了实现的简单，但换不来灵活性。

------

**Linux 的第一个进程和 xv6 一样，也是手工构造的。**

Linux 内核启动时，同样面对"先有鸡还是先有蛋"的问题——第一个进程不能靠 `fork` 创建，因为还没有任何进程。

Linux 的做法和 xv6 的 `userinit()` 思路一致：内核在编译时就在数据段里嵌入一个静态构造好的 `task_struct`，叫做 `init_task`，对应 PID 0，也叫 `swapper` 或 `idle` 进程。它从不进入用户态，只在没有任何进程可运行时让 CPU 暂停等待中断——和 xv6 调度器里 `wfi` 指令的作用相同。

PID 0 用 `kernel_thread()` 创建出 PID 1（`kernel_init`）和 PID 2（`kthreadd`）。PID 2 从此专门负责创建其他内核线程。PID 1 则调用 `do_execve()` 把自己替换成 `/sbin/init`（现代系统通常是 `systemd`），成为所有用户进程的祖先——这和 xv6 的 `initcode` 调用 `exec("/init")` 是完全相同的思路。

------

**把 xv6 和 Linux 并排对照：**

```
xv6                                Linux
──────────────────────────────     ──────────────────────────────────
内核是代码，不是进程                 内核是代码，不是进程（相同）

proc[64] 固定数组                   task_struct 动态分配 + 双向链表

proc[] 里全是用户进程               task_struct 里混有用户进程和内核线程
                                    内核线程：mm == NULL，永远在内核态

调度器：wfi 等中断                  idle 进程（PID 0）：hlt/wfi 等中断

userinit() 手工构造第一个进程       init_task 静态构造 PID 0
                                    PID 0 → kernel_thread → PID 1、PID 2
                                    PID 1 → exec("/sbin/init") → systemd
                                    PID 2 → kthreadd，负责创建内核线程

之后所有进程靠 fork()               之后所有用户进程靠 fork()（相同）
                                    之后所有内核线程靠 kthreadd 创建
```

xv6 建立了这套模型最干净的骨架：内核是代码，进程表是账本，调度器是分配者，第一个进程靠手工构造。Linux 在这个骨架上加了内核线程、动态进程表、更复杂的调度器，但骨架本身没有变。读懂了 xv6，再去读 Linux 的 `kernel/fork.c`、`kernel/sched/core.c`，会发现那些复杂的代码背后，走的仍然是这条相同的逻辑。
