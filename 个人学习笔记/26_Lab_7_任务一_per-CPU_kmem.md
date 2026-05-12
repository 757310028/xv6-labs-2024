------

# 第二十六讲：Lab 7 任务一 —— per-CPU `kmem`

------

## 【章节导读】

**我们已经知道什么：**

第一，我们手里已经有一份完整的"自旋锁"知识：`acquire` 里那个 `while` 循环在拿不到锁时会原地空转 CPU；`push_off / pop_off` 在持锁期间关中断；`__sync_lock_test_and_set` 编译成 RISC-V 的 `amoswap`，把"检查 + 写入"合成一条不可打断的原子指令。这部分见第二十四讲。

第二，我们在第二十五讲里已经把 Lab 7 的整张图理清了：

- 当前 `kalloc.c` 的形态是"一份共享数据 `kmem.freelist` + 一把锁 `kmem.lock`"，所有 CPU 的 `kalloc / kfree` 都得抢这一把锁；
- `kalloctest` 的 `tot=` 是"自旋等待的累计次数"，单把锁版本下这个数字会非常大；
- 解决方向是"把一份共享数据拆成 N 份，每份配一把自己的锁"；
- 因为空闲物理页"没有身份"（谁分到的 4KB 都一样），所以 `kmem` 可以按 **CPU 编号**直接拆，每个 CPU 一份独立的 `freelist + lock`；
- 拆完之后会出现"本 CPU 自己 freelist 空了，要去别的 CPU 借"的情况，借的时候如果同时握两把锁、又按相反顺序，就可能形成死锁。任务一里我们采用最稳的写法——**先放再拿**，任何时刻只持有一把锁，从源头上避免死锁。

第三，分支切换的动作也已经做过：`git checkout lock` 之后 `kalloc.c` 回到"单把粗锁"的起点，`user/kalloctest.c` 出现，`make qemu` 进去跑 `kalloctest` 能看到 `acquire: tot= 33035` 这种数字。

**我们还不知道什么：**

到目前为止我们只在脑子里把方案走过一遍——"per-CPU 一份、空了去借、借时不持锁"。落到代码上还有几件事没具体回答：

1. 数据结构具体怎么写？`kmem` 改成数组之后，每一份的 lock 名字怎么区分？（影响 `kalloctest` 输出里看到的是 `kmem` 还是 `kmem_cpu_N`）
2. `kinit()` 一开始要把整段空闲物理内存挂到 freelist 上，现在有 8 份 freelist，初始空闲页该放进哪一份？
3. `kalloc / kfree` 怎么知道"当前是哪个 CPU"？为什么这一步必须放在 `push_off` 里？
4. "借页"的代码具体长什么样？怎么保证任意时刻只持一把锁？
5. 改完之后怎么验证？`kalloctest` 的三个子测试（test1 / test2 / test3）分别在测什么？通过的标准是什么？

这一讲就是把这五件事一件一件做完。

**这一章要解决的问题：**

把第二十五讲里给出的方案，落到 `kernel/kalloc.c` 的具体代码上：

- 把单实例的 `kmem` 改成 `kmem[NCPU]`；
- 重写 `kinit / kalloc / kfree`，让默认路径只摸"当前 CPU 那一份"；
- 当当前 CPU 自己的 freelist 空时，按"先放自己、再去别人那借、然后再拿回自己"的顺序借页，整个过程任意时刻最多只持一把锁；
- 跑 `kalloctest`，让 `kmem` 那一族锁的 `tot` 全部接近 0（或在评分脚本允许的小数字以内）；同时还要保证 `usertests` 仍然全通过。

**讲解思路：**

第一节：先把"为什么这一改是安全的"补足——`kalloc / kfree` 是 xv6 里被调用最频繁的内存接口之一，改它要保证三件事：① 不丢页（kfree 进去的总能再 kalloc 出来）、② 不重复分配（同一页不会被两个 CPU 同时拿到）、③ 在借页失败时不会"假装拿到了页但返回了野指针"。把这三个约束写明白，后面写代码时一直对照它们。

第二节：改数据结构。把 `kmem` 改成 `kmem[NCPU]`，把锁名字改成带 CPU 编号的形式。

第三节：改 `kinit`。讲清楚"为什么所有初始页只挂在 `kmem[0]` 上是可以的"。

第四节：改 `kfree`。这是最简单的一步——只摸当前 CPU 自己那一份。

第五节：改 `kalloc`。两段——本地有页直接摘；本地没页时走"借页"慢路径。重点讲为什么用"先放再拿"。

第六节：把 `cpuid()` 和 `push_off / pop_off` 的配套关系单独再点一遍——这是任务一里最容易写错的细节。

第七节：完整代码 + 注释。

第八节：编译、运行、跑 `kalloctest`，看 `tot` 怎么从几万降到接近 0。

**学完之后我们能做到的：**

能独立完成 `kalloc.c` 的全部改动；能解释为什么"先放再拿"足以避免死锁；能在 `kalloctest` 的输出里读出"哪把锁还有竞争、有多少"；并且能复用同一套思路去做任务二（按桶拆 buffer cache 时，借 buf 的写法骨架完全一样）。

------

## 一、动手前先把"不能破坏的三件事"写下来

之所以要先停下来写这三条，是因为 `kalloc / kfree` 改坏了不会立刻爆炸——它的错误经常以一种很隐蔽的形式出现：跑了几秒钟之后某个进程突然 panic，或者 `usertests` 里某个 case 莫名失败。等到那时再去回查"我是哪一步写错的"会非常痛苦。把约束先列出来，每写一段代码都对照一遍，能少走很多弯路。

**约束一：不能丢页。**

`kfree(p)` 进去的那一页，之后必须能被某次 `kalloc()` 再取出来。如果中间因为代码错误"把它放进了一个谁也访问不到的地方"，这一页就永远被泄露了。`kalloctest` 的 `test2` 专门测这个——反复 `countfree()`，发现总空闲页数前后不一致就报 `losing pages`。

**约束二：不能把同一页给两个 CPU。**

`freelist` 的修改（摘头、加头）必须在持有对应那把 `kmem[i].lock` 的状态下进行。任何"先读 freelist 再去 acquire" 的写法都是错的——读到之后到 acquire 之间可能有别的 CPU 抢先动手。

**约束三：借页失败也要返回合法值。**

`kalloc` 的接口约定是：成功返回页指针；**实在拿不到时返回 0**。绝不能"走到 return 时根本没拿到页却返回了一个非 0 值"——上层代码看到非 0 会去 `memset / memcpy`，瞬间踩到野地址。

带着这三条往下走。

------

## 二、改数据结构：从单实例到 per-CPU 数组

**目标文件：** `kernel/kalloc.c`

**目标位置：** 文件顶部那段全局结构体定义。

### 2.1 原来的样子

```c
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;
```

整台机器一份。`acquire(&kmem.lock)` 抢的是唯一这一把。

### 2.2 改成什么样

```c
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem[NCPU];
```

`NCPU` 在 `kernel/param.h` 里被定义为 8（第二十五讲已经点过）。所以这一改之后，全局区里会有 8 份独立的 `(lock, freelist)`。每一份各管各的。

只改类型还不够——锁本身要先 `initlock(&lk, "name")` 才能用。原来的 `kinit` 里写的是：

```c
initlock(&kmem.lock, "kmem");
```

现在有 8 把锁，要 8 次 `initlock`。而且最好给每把锁起一个**带编号的名字**，比如 `"kmem_cpu_0" ... "kmem_cpu_7"`，理由有两个：

- `kalloctest` 输出每把锁的 `tot=` 时会带上锁名字。如果 8 把锁都叫 `kmem`，输出里就分不清谁是谁了；
- 死锁/竞争调试时也是同样的问题。

为了写起来不麻烦，我们用一个 8 元素的静态字符串数组：

```c
char *kmem_lock_names[NCPU] = {
  "kmem_cpu_0", "kmem_cpu_1", "kmem_cpu_2", "kmem_cpu_3",
  "kmem_cpu_4", "kmem_cpu_5", "kmem_cpu_6", "kmem_cpu_7",
};
```

之后在 `kinit` 里循环 `initlock(&kmem[i].lock, kmem_lock_names[i])`。

> 涉及到 `initlock` 这个函数：在第二十四讲里我们看过它，作用是把一把 `struct spinlock` 初始化成"未持有"状态、并记录名字（仅用于调试输出）。它必须在第一次 `acquire` 这把锁之前调用一次。

------

## 三、改 `kinit`：所有初始页全部挂到 `kmem[0]`

### 3.1 原来的样子

```c
void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void*)PHYSTOP);
}
```

`freerange` 把 `end` 到 `PHYSTOP` 之间的整段空闲物理内存按 4KB 切片，每一片调一次 `kfree` 挂进 `kmem.freelist`。

### 3.2 这一步要面对的问题

`kinit()` 是在系统启动早期跑的，那时候只有 CPU 0 在动，CPU 1 ~ CPU 7 还没启动。在这种"只有一个 CPU 在工作"的环境里，再去问"这一页该挂在哪个 CPU 上"是没意义的——因为只有 CPU 0 能调 `kinit`，调用 `cpuid()` 永远返回 0。

那这些初始空闲页就**全部进 `kmem[0].freelist`**。这么做的代价在第二十五讲里点过了：CPU 1 ~ CPU 7 第一次调 `kalloc` 时本地是空的，必须立刻走"借页"那条慢路径。我们接受这个代价——借页路径本来就是为这种情况准备的，第一次每个 CPU 各借一批就分散开了，后续不会再大规模触发。

### 3.3 改成什么样

```c
void
kinit()
{
  for (int i = 0; i < NCPU; i++) {
    initlock(&kmem[i].lock, kmem_lock_names[i]);
  }
  freerange(end, (void*)PHYSTOP);
}
```

两件事：

1. 把 8 把锁全部 `initlock` 一遍。**所有锁都必须 init**，哪怕 `kmem[1] ~ kmem[7]` 此刻 freelist 是空的——后面 `kalloc` 走借页路径时，会 `acquire(&kmem[1].lock)`，没 init 过的锁直接用是未定义行为。
2. `freerange` 调一次就够了。它内部会循环调 `kfree`，每个 `kfree` 此时跑在 CPU 0 上，自然就把页挂进 `kmem[0].freelist`——前提是我们下一节改的 `kfree` 用 `cpuid()` 决定挂去哪一份。

------

## 四、改 `kfree`：把页放回当前 CPU 那一份

`kfree` 比 `kalloc` 简单，因为它只需要做一件事：把刚释放的页挂到 freelist 头部。

### 4.1 原来的样子

```c
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}
```

前面的合法性检查（地址对齐、地址范围）和 `memset` 都不动，只改最后那段加锁挂链表的部分。

### 4.2 这一步要面对的问题

挂到当前 CPU 那一份就行。当前 CPU 的编号怎么拿？xv6 提供了 `cpuid()`，它内部读 `tp` 寄存器（xv6 启动早期把每个 CPU 的编号存进各自的 `tp`）。

但 `cpuid()` 有一个**强约束**：必须在中断关闭的状态下调用，否则结果不可信。原因是——如果中断没关，调到一半 CPU 被时钟中断抢走，调度器把当前线程迁到别的 CPU 上去，再回来时 `cpuid()` 返回的就不是原来那个数了。本来想把页放进 `kmem[0]`，最后放进了 `kmem[3]`。这种错误极难复现也极难调试。

标准写法是把 `cpuid()` 夹在 `push_off() / pop_off()` 之间：

```c
push_off();
int id = cpuid();
pop_off();
```

`push_off` 关中断并把"嵌套层数 noff"加 1，`pop_off` 把 noff 减 1，归零时才真正恢复中断（第二十四讲第七节）。

不过 `kfree` 这里有个更省事的写法：`acquire(&kmem[id].lock)` 自己内部就调 `push_off`，`release` 时再 `pop_off`。所以我们可以让"取 id"和"上锁"之间共享同一个关中断窗口——只要在 acquire 之前关中断、release 之后再开就行：

```c
push_off();
int id = cpuid();
acquire(&kmem[id].lock);
r->next = kmem[id].freelist;
kmem[id].freelist = r;
release(&kmem[id].lock);
pop_off();
```

> 这里 `push_off / pop_off` 不是"多关一道"——`acquire` 内部确实还会 `push_off` 一次，但它和外层的 `push_off` 是配对的，noff 会从 0 加到 1 再加到 2，release 把它减回 1，外层 `pop_off` 再减到 0。中断在最外层 `pop_off` 时才真正打开。两层嵌套是安全的，不影响行为。

### 4.3 改成什么样

```c
void
kfree(void *pa)
{
  struct run *r;
  int id;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  push_off();
  id = cpuid();
  acquire(&kmem[id].lock);
  r->next = kmem[id].freelist;
  kmem[id].freelist = r;
  release(&kmem[id].lock);
  pop_off();
}
```

对照第一节的三条约束自查：

- 不丢页：页一定会被挂进某个 `kmem[id].freelist`，没有任何路径会丢；
- 不重分：修改 freelist 在 `acquire` 内进行，同一时刻只有一个 CPU 能改这一份；
- 借页失败时返回合法值：这条对 `kfree` 不适用（kfree 不返回值），下一节再对照。

------

## 五、改 `kalloc`：本地有页直接摘，本地空了去借

这是任务一的核心改动。我们分两段写：先写"本地有页"的快路径，再写"本地空了"的慢路径。

### 5.1 快路径：本地 freelist 非空

逻辑和原来几乎一样，唯一区别是把 `kmem` 替换成 `kmem[id]`：

```c
push_off();
id = cpuid();
acquire(&kmem[id].lock);
r = kmem[id].freelist;
if (r) {
  kmem[id].freelist = r->next;
  release(&kmem[id].lock);
  pop_off();
  memset((char*)r, 5, PGSIZE);  // fill with junk
  return (void*)r;
}
// 走到这里说明本地 freelist 是空的
release(&kmem[id].lock);
pop_off();
```

注意两件事：

1. **`memset` 不放在锁里**。把 4KB 内存全部填一个字节是耗时操作，放在锁里会让其他 CPU 在它们自己的 `kmem[id].lock` 上等。我们这里 `release` 之后才 `memset`——因为这一页此时已经从 freelist 里摘下来了，是当前 CPU 独占的，不需要锁保护。
2. **走到"本地空了"那个分支时，必须先 `release` 再 `pop_off`**，把当前 CPU 自己的锁彻底放掉。下一节借页时要 acquire 别人的锁——如果手里还握着自己的锁去 acquire 别人的，就回到了第二十五讲第八节那个会形成死锁的写法。

### 5.2 慢路径：去别的 CPU 那借一页

到这一步我们已经放掉了自己的锁，手里**没有任何锁**。现在的任务是：找一个 freelist 非空的别的 CPU，从它的 freelist 头部摘一页回来。

```c
// 已经 release 了自己的锁,也 pop_off 了
for (int i = 0; i < NCPU; i++) {
  if (i == id) continue;          // 不用看自己
  acquire(&kmem[i].lock);
  if (kmem[i].freelist) {
    r = kmem[i].freelist;
    kmem[i].freelist = r->next;
    release(&kmem[i].lock);
    break;
  }
  release(&kmem[i].lock);
}
```

几个关键点：

**关键点 1：每次只持一把锁。**

循环里每一轮的 `acquire(&kmem[i].lock)` 和 `release(&kmem[i].lock)` 是一对——要么里面有页摘走 `release` 完跳出，要么里面没页 `release` 完进入下一轮。**整个循环中任意时刻最多只持有一把锁**。这就是第二十五讲第八节"先放再拿"的做法在任务一里的具体形式。死锁的两个必要条件（同时持两把锁 + 顺序相反）一个都不满足，所以借页路径从根上没有死锁的可能。

**关键点 2：`id` 不需要在借页循环里重新算。**

借页过程中我们没持任何锁，理论上可能被中断、被调度到别的 CPU 上去。但即使被迁了也没关系——`id` 已经在快路径里取过了，借页路径只是想"从别人那拿一页"，结果是要返回给调用者的，不依赖"我此刻是哪个 CPU"。把借到的页当成普通返回值就行。

> 严谨地说，如果非要追求"借到的页一定挂回当前 CPU 的某个数据结构"，需要在借页前后再分别 push_off / cpuid，但任务一里我们只是要把页返回给调用者（上层会通过 kfree 在合适时机归还），所以不需要这一步。

**关键点 3：循环跑完一圈没找到非空的 freelist，怎么办？**

`r` 此时还是 0，正好对应"系统真的没有空闲物理内存"——按约束三，`kalloc` 在这种情况下就是要返回 0。所以代码不需要专门处理"借不到"的情况，让 `r` 自然落到下面的 `if (r) memset...` 之外，最终 `return (void*)r;` 返回 0。

### 5.3 把两段合起来

```c
void *
kalloc(void)
{
  struct run *r;
  int id;

  push_off();
  id = cpuid();
  acquire(&kmem[id].lock);
  r = kmem[id].freelist;
  if (r) {
    kmem[id].freelist = r->next;
    release(&kmem[id].lock);
    pop_off();
  } else {
    // 本地 freelist 空,去别的 CPU 借
    release(&kmem[id].lock);
    pop_off();
    for (int i = 0; i < NCPU; i++) {
      if (i == id) continue;
      acquire(&kmem[i].lock);
      if (kmem[i].freelist) {
        r = kmem[i].freelist;
        kmem[i].freelist = r->next;
        release(&kmem[i].lock);
        break;
      }
      release(&kmem[i].lock);
    }
  }

  if (r)
    memset((char*)r, 5, PGSIZE);  // fill with junk
  return (void*)r;
}
```

再对照三条约束：

- **不丢页**：从某个 `kmem[i].freelist` 摘下后只走两条出口——一是被 `memset` 之后 return 出去（上层会用，用完会 kfree 回来），二是 `r` 始终为 0 直接返回（这种情况下根本没摘下任何页）。没有"摘了但丢了"的可能。
- **不重分**：摘页（`r = ...; freelist = r->next`）这两步都在 `acquire(&kmem[i].lock)` 里完成，原子性由锁保证。
- **借不到时返回合法值**：循环结束 `r` 仍为 0 时，最后 `return (void*)r` 就是返回 0，符合 `kalloc` 的接口约定。

------

## 六、`cpuid()` 和 `push_off / pop_off` 的配套关系——再点一遍

这一点反复出现，专门拎出来强调一次：

**规则**：调用 `cpuid()` 时，中断必须是关的。

**写法**：

```c
push_off();
int id = cpuid();
// 在这里可以放心地用 id（已经关中断）
// 接下来可以直接 acquire(&kmem[id].lock),也可以 pop_off 后再 acquire
```

**两种合法的收尾方式**：

1. 一拿到 id 立刻 `pop_off()`，之后再 `acquire`：

   ```c
   push_off();
   id = cpuid();
   pop_off();
   acquire(&kmem[id].lock);
   ```

   这种写法可读性最好，缺点是 `pop_off` 到 `acquire` 之间中断是开的，理论上可能被中断、被调度到别的 CPU 上——这时 `id` 已经过期了，但因为下一步是 `acquire`，里面会自己再 `push_off`，所以也只是"上错锁"（拿了不属于当前 CPU 的锁），不会破坏正确性，只是失去了 per-CPU 的性能优势。

2. 不立刻 `pop_off`，让 `acquire` 自己再嵌一层：

   ```c
   push_off();
   id = cpuid();
   acquire(&kmem[id].lock);
   // ... 操作 ...
   release(&kmem[id].lock);
   pop_off();
   ```

   这种写法的好处是"从拿 id 到拿锁"之间中断一直是关的，`id` 永远不会过期。任务一里 kfree / kalloc 的快路径都用这种写法。

**绝对不能写的形式**：

```c
int id = cpuid();          // 错!此时中断可能是开的
acquire(&kmem[id].lock);
```

如果中断开着，`cpuid()` 拿到的编号在被 `acquire` 用之前可能就已经过时了。

------

## 七、完整代码

把整份 `kalloc.c` 完整改完之后长这样（注释里说明每段的作用）：

```c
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

// 8 把锁的名字,initlock 时用,方便 kalloctest 输出区分
char *kmem_lock_names[NCPU] = {
  "kmem_cpu_0", "kmem_cpu_1", "kmem_cpu_2", "kmem_cpu_3",
  "kmem_cpu_4", "kmem_cpu_5", "kmem_cpu_6", "kmem_cpu_7",
};

// 整台机器 8 份独立的 (lock + freelist)
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem[NCPU];

void
kinit()
{
  // 启动期间只有 CPU 0 在跑,所以 freerange 里的 kfree
  // 全部会通过 cpuid() == 0 把页挂进 kmem[0].freelist
  for (int i = 0; i < NCPU; i++) {
    initlock(&kmem[i].lock, kmem_lock_names[i]);
  }
  freerange(end, (void*)PHYSTOP);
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
  int id;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  // 把页挂到"当前 CPU 那一份" freelist 的头部
  push_off();              // 关中断,让 cpuid() 结果可信
  id = cpuid();
  acquire(&kmem[id].lock);
  r->next = kmem[id].freelist;
  kmem[id].freelist = r;
  release(&kmem[id].lock);
  pop_off();
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;
  int id;

  push_off();
  id = cpuid();
  acquire(&kmem[id].lock);
  r = kmem[id].freelist;
  if (r) {
    // 快路径:本 CPU freelist 非空,直接摘头部
    kmem[id].freelist = r->next;
    release(&kmem[id].lock);
    pop_off();
  } else {
    // 慢路径:本 CPU freelist 空了,去别的 CPU 借
    // 关键:先放掉自己的锁,任意时刻最多只持一把锁,根上避免死锁
    release(&kmem[id].lock);
    pop_off();
    for (int i = 0; i < NCPU; i++) {
      if (i == id) continue;
      acquire(&kmem[i].lock);
      if (kmem[i].freelist) {
        r = kmem[i].freelist;
        kmem[i].freelist = r->next;
        release(&kmem[i].lock);
        break;                       // 借到了,跳出
      }
      release(&kmem[i].lock);        // 这一份也是空的,继续看下一份
    }
  }

  // 如果一圈下来 r 还是 0,说明全系统真的没空闲页了——按 kalloc 接口约定,直接返回 0
  if (r)
    memset((char*)r, 5, PGSIZE);     // fill with junk
  return (void*)r;
}
```

`defs.h` / `main.c` / `param.h` 这些**全部不动**。任务一的所有改动只发生在 `kernel/kalloc.c` 这一个文件里。

------

## 八、如何运行和验证

### 8.1 文件放在哪里

`kalloc.c` 的位置就是 `kernel/kalloc.c`，直接用 VSCode 打开改写、保存即可，不需要新增任何文件、也不需要改任何其他文件。

### 8.2 Makefile 要不要改

**不用改。** 这一点要专门说明一下，因为 Lab 6 任务二里我们曾在 `Makefile` 里手动加过 `$K/sysnet.o`。任务一不一样：

打开 lock 分支的 `Makefile`，能看到这两段：

```makefile
ifeq ($(LAB),lock)
OBJS += \
	$K/stats.o\
	$K/sprintf.o
endif
```

```makefile
ifeq ($(LAB),lock)
UPROGS += \
	$U/_stats
endif
```

意思是：**当 `LAB=lock` 时，自动多编译两个内核对象 `stats.o / sprintf.o`（用于 `kalloctest` 读取锁的统计信息）和一个用户程序 `_stats`。** `kalloctest` 和 `bcachetest` 这两个测试程序则在 Makefile 更下方一处通用的 UPROGS 列表里被无条件加上。

而 `LAB=lock` 这一行被设置在 `conf/lab.mk` 里：

```
LAB=lock
```

这个文件在切到 lock 分支时已经一并切过来了，我们不需要做任何事。`make qemu` 自然就会带上正确的编译选项。

> Lab 6 任务二需要手动改 Makefile，是因为 `sysnet.c` 这个文件本来不在 net 分支的 Makefile 列表里，要我们自己加。Lab 7 的所有目标文件都已经写进 lock 分支的 Makefile 了，我们只动 `.c` 内容，不动构建系统。

### 8.3 编译并启动

在 xv6 根目录下：

```bash
make clean
make qemu
```

`make clean` 把上一次的 `.o`、`fs.img` 之类的产物清掉，避免和之前 net 分支的产物混在一起。

`make qemu` 编译并启动 xv6。启动成功会看到熟悉的 `$` 提示符。

如果编译报错——常见错误是：

- 忘了在 `kinit` 里循环 `initlock`，编译没报错，但运行时 `acquire(&kmem[i].lock)` 触发 panic：`acquire`（因为没初始化的锁里 `locked` 字段是栈/bss 的随机值，可能恰好是 1，但运气好时是 0，所以这种错误有时不立刻爆）；
- `kmem_lock_names` 写成局部数组、把 `static` 漏了或位置不对——基本不会出问题，只要它在 `kinit` 调用 `initlock` 时是有效字符串就行。

### 8.4 跑 `kalloctest`

在 `$` 下输入：

```text
$ kalloctest
```

正确的输出大致长这样（具体数字会因机器、QEMU 调度有少量浮动）：

```text
start test1
test1 results:
--- lock kmem/bcache stats
lock: kmem_cpu_0: #fetch-and-add 0 #acquire() XXXXX
lock: kmem_cpu_1: #fetch-and-add 0 #acquire() XXXXX
lock: kmem_cpu_2: #fetch-and-add 0 #acquire() XXXXX
lock: kmem_cpu_3: #fetch-and-add 0 #acquire() XXXXX
... (其余 kmem_cpu_N 也全部 #fetch-and-add 0)
lock: bcache: #fetch-and-add NNNNN #acquire() XXXXX
--- top 5 contended locks:
... (这里不应再有 kmem_cpu_* 出现在 top)
tot= 0
test1 OK
start test2
total free number of pages: ...
.....
test2 OK
start test3
...
test3 OK
```

关注三件事：

1. **`tot= 0` 那一行就是任务一通过的标志。** `tot` 是这次测试里所有 `kmem_cpu_*` 锁的累计自旋次数。如果我们的 per-CPU 拆分起作用了，每个 CPU 默认只摸自己那把锁，几乎不会和别的 CPU 抢，`tot` 就接近 0；评分脚本要求 `n - m < 10`（这是 `kalloctest.c` 里 `if(n-m < 10) test1 OK` 那个判断），换句话说 `kmem` 那一族锁加起来自旋次数不到 10 次就算过。
2. **`test2 OK`** 表示 `countfree` 多次调用得到的空闲页数前后一致，没丢页——对应第一节约束一。
3. **`test3 OK`** 表示在一个子进程反复 `sbrk` 制造借页压力、另一个子进程同时反复 `countfree` 的情况下，依然不丢页、也没死锁——对应第一节约束一 + 借页路径的正确性。

### 8.5 跑 `usertests`

任务一通过 `kalloctest` 还不够，因为 `kmem` 是被全内核共享的接口，改坏了会以非常奇怪的方式波及到其他地方。必须再跑一次 `usertests` 看是不是全部 PASS：

```text
$ usertests
```

这个测试会跑很多分钟，最后应该看到：

```text
ALL TESTS PASSED
```

如果中间有 case 失败，最常见的原因是：

- `freerange` 阶段调 `kfree` 时 `cpuid()` 拿到的不是 0（理论上不应该发生，除非启动顺序被改），导致初始页没全部进 `kmem[0]`；
- 借页循环里某一轮 `release` 漏写，导致死锁，表现为 `usertests` 卡在某个 case 上不动；
- 慢路径里把 `if (kmem[i].freelist)` 写成了 `if (kmem[id].freelist)`——这类拼写错误，编译器不会报，运行时会出现"借页永远失败"或"摘了自己的页给自己"的现象。

### 8.6 跑 `make grade` 看分数

xv6 提供了一个评分脚本，跑完它能直接看到 `kalloctest`、`usertests` 的官方判定：

```bash
make grade
```

任务一相关的两项应该都是 PASS：

```
== Test kalloctest: test1 == kalloctest: test1: OK
== Test kalloctest: test2 == kalloctest: test2: OK
== Test kalloctest: test3 == kalloctest: test3: OK
== Test kalloctest: sbrkmuch == kalloctest: sbrkmuch: OK
== Test running kalloctest == kalloctest: OK
== Test   kalloctest: test1 ==   kalloctest: test1: OK
== Test   kalloctest: test2 ==   kalloctest: test2: OK
== Test   kalloctest: test3 ==   kalloctest: test3: OK
== Test usertests == (running ...)
== Test   usertests: ... == ... : OK
... (有很多行)
```

（`bcachetest` 这一段还会显示 FAIL，那是任务二的事，下一讲再处理。）

------

## 九、小结

把整条推导链按发生顺序排一次：

```
单 kmem.lock 在多核高并发下竞争严重(第二十五讲已经证明过)
              ↓
方向:把 kmem 拆成 NCPU 份,每份自己一对 (lock, freelist)
              ↓
落到代码:
  数据结构      kmem  →  kmem[NCPU],配 8 元素字符串数组起带编号的锁名
  kinit         循环 initlock 8 把锁; freerange 仍然只跑一次
                (所有初始空闲页自然全部进 kmem[0])
  kfree         push_off → cpuid → acquire(kmem[id]) → 挂头 → release → pop_off
  kalloc 快路径 push_off → cpuid → acquire(kmem[id]) → 摘头 → release → pop_off
  kalloc 慢路径 释放自己的锁 → 循环遍历别的 CPU
                每轮 acquire(kmem[i]) → 看有没有 → 摘头或 release 继续 → break
              ↓
关键性质:借页过程中任意时刻最多只持一把锁
        → 死锁的两个必要条件(同时持两把锁 + 顺序相反)一个都不满足
        → 借页路径从根上没有死锁可能
              ↓
验证:make clean && make qemu
     $ kalloctest        → "tot= 0" 且 test1/test2/test3 都 OK
     $ usertests         → ALL TESTS PASSED
     make grade          → kalloctest 系列 + usertests 全部 OK
```

任务一的所有改动都集中在 `kernel/kalloc.c` 一个文件里，不动 Makefile、不动其他文件。改完之后 `kmem` 一族锁的 `tot` 从几万降到接近 0，多核 `kalloc / kfree` 的吞吐量就真正能用上多个核心了。

下一讲（第二十七讲）走任务二：把 `bcache` 拆成哈希桶。任务二的"偷 buf"路径比任务一的"借页"频繁得多，不能完全用"先放再拿"的最稳写法，会引入"按桶编号固定顺序加锁"这种新手法。但骨架——"拆成多份各自一把锁、本地耗尽时去别处借、借时小心死锁"——和任务一完全一致。
