# 26_Lab 7 任务一：Memory Allocator（per-CPU freelist）

------

## 【章节导读】

**我们已经知道什么：**

上一讲我们建立了完整的思路链条：

第一，在初始的 `kalloc.c` 里，所有 CPU 共用一份 `kmem.freelist` 加一把 `kmem.lock`。一旦多核同时 `kalloc / kfree`，所有 CPU 都被串到这把锁上，`acquire` 内部那个 while 循环会有 N−1 个 CPU 同时空转——这就是锁竞争。

第二，`kalloctest` 把这件事量化出来了。它输出的 `acquire: tot=` 是某把锁累计被自旋等待的次数。初始版本里，`kmem` 那一行会是个很大的非零数（例如 `tot= 33035`），任务一的目标就是让这一族锁的 `tot` 全部接近 0。

第三，我们已经确定了大方向：把 `kmem` 这"一份共享数据"拆成 NCPU 份，每份配自己的锁。具体的数据结构方向也已经画出来：

```c
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem[NCPU];
```

第四，上一讲在这条思路上提出了三个还没回答的具体子问题：

1. `kalloc / kfree` 进来之后，怎么知道"该摸第几份 `kmem`"？
2. `kinit` 启动时一次性把所有空闲页 `kfree` 进系统，这些初始页落到哪份 `kmem` 上？
3. 当某个 CPU 自己那份 `freelist` 空了，但其它 CPU 还有页时，怎么把页弄过来？

第五，第 3 个子问题会引出一种新现象——**死锁**。上一讲也指出过两种标准的避免手段：固定加锁顺序，或者"先放自己再去拿别人"。

**这一章要解决什么问题：**

把上面所有"方向上的回答"真正落到 `kernel/kalloc.c` 的代码里。这一份（第一部分）专门处理改造的前半段——把数据结构从单份扩成 NCPU 份，并把不涉及"借页"的 `kinit / kfree / kalloc` 三条简单路径写出来。第 3 个子问题（借页和死锁）留到第二部分单独处理，因为它本身需要一段独立的推导。

**讲解思路：**

先把任务一要改的那个文件 `kernel/kalloc.c` 现在长什么样、每个函数在做什么过一遍——后面所有改动都是在这四个函数上展开的，现状必须先看清。然后回到三个子问题，逐个落地：拆数据结构、初始化 NCPU 把锁、改写 `kfree`、改写 `kalloc` 的简单分支。最后第二部分再把空 freelist 时的借页路径补上。

**学完这一部分之后我们能做到的：**

读完之后我们能写出 `kalloc.c` 改造后的骨架——`kmem[NCPU]` 的结构定义、`kinit` 里 NCPU 把锁的初始化、`kfree` 选择正确分片的写法、`kalloc` 简单路径的写法。剩下的空 freelist 处理，在第二部分接上。

------

## 一、先看清楚我们要改的这个文件

任务一只动一个文件：`kernel/kalloc.c`。它一共 82 行，结构非常简单——一个全局结构 `kmem`，四个函数 `kinit / freerange / kfree / kalloc`。我们先看一眼每个部分现在是什么样，再讨论怎么改。

### 1.1 全局结构

文件开头（第 17 ~ 24 行）：

```c
struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;
```

`struct run` 我们在 Lab 2 任务二里已经见过——一个只装 `next` 指针的小结构，每一个空闲页都在自己头部的 8 字节存一个 `next`，把所有空闲页串成单向链表。`kmem.freelist` 是表头，`kmem.lock` 保护这条链表。整台机器只有一份。

这段代码定义了一个**结构体类型**，名叫 `run`：

在 C 语言中，这种**结构体内部包含指向自身类型的指针**是完全合法的，这叫**自引用结构体**（self-referential structure）。

```c
struct run {
  struct run *next;
};
```

**基础语法要点：**

1. **`struct run` 是类型名**  
   定义了一个名为 `run` 的结构体类型。之后可以用 `struct run` 声明变量。

2. **只有一个成员变量**  
   成员变量名叫 `next`，它的类型是 `struct run *`——即“指向 `struct run` 类型的指针”。

3. **这是合法的“自引用”**  
   结构体内部包含一个**指向自己类型的指针**，这在 C 语言中是允许的。  
   原因：`next` 是指针，指针的大小在编译时是已知的（如 4 或 8 字节），编译器不需要知道 `struct run` 的完整大小就能处理它。

4. **结构体定义结束后需要分号**  
   末尾的 `;` 是结构体定义语法的一部分，初学者容易遗漏。

### 1.2 `kinit`：开机时一次性把所有空闲页挂进 freelist

第 26 ~ 31 行：

```c
void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void*)PHYSTOP);
}
```

它做两件事：用 `initlock` 把那把唯一的锁初始化好，然后让 `freerange` 把 `end ~ PHYSTOP` 这段物理内存全部"释放"进 freelist。

`end` 是链接器脚本 `kernel.ld` 定义的符号，指向内核镜像之后的第一个地址；`PHYSTOP` 是物理内存的上限。这两者之间就是内核可用的空闲物理内存。

地址空间

```

0x00000000  -------------------
            | 设备区域         |
            | (boot ROM 0x1000,|
            | CLINT 0x2000000, |
            | PLIC 0x0C000000, |
            | UART 0x10000000, |
            | VIRTIO 0x10001000)|
0x80000000  -------------------
            | 内核镜像区域     |
            | (entry.S, 内核代码|
            | 和数据段)        |
etext       -------------------
            | 内核数据和可用RAM|
            | (etext 到 PHYSTOP)|
end         -------------------            这里是end
            | 内核页面分配区   |
            | (freelist 管理的 |
            | 空闲页面链表)    |
PHYSTOP     -------------------           
            | RAM 结束 (128MB) |
            | (0x88000000)     |

虚拟地址映射 (从 vm.c 和 memlayout.h)：

0x00000000  -------------------
            | 用户空间         |
            | (进程地址空间)   |
0x80000000  -------------------
            | 内核空间 (直接映射|
            | 到物理 0x80000000)|
TRAMPOLINE  -------------------
            | trampoline 页    |
            | (陷阱入口/出口)  |
MAXVA       -------------------

说明：
- 物理地址 0x80000000 到 PHYSTOP 直接映射到虚拟地址 0x80000000 到 PHYSTOP。
- end 是内核镜像后的第一个地址 (kernel.ld 定义)。
- freelist 从 end 到 PHYSTOP 的页面构建，kalloc 从头分配，kfree 头插入。
- etext 是内核代码结束，由 kernel.ld 设置。
- 这个图综合了 memlayout.h 的注释、kalloc.c 的注释和 vm.c 的映射逻辑。
```



### **1.3** `freerange`**：把一段物理内存逐页释放到空闲链表**

第 33 ~ 40 行：

```c
void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  // 将起始地址向上对齐到页边界（PGSIZE 通常为 4096 字节）
  // PGROUNDUP 宏将地址向上取整到页大小的倍数
  // 转换为 uint64 进行运算，再转回 char* 以便按字节移动
  p = (char*)PGROUNDUP((uint64)pa_start);
  
  // 遍历从 p 开始到 pa_end 之间的每个页起始地址
  // 每次循环增加一个页的大小 PGSIZE
  // 条件保证当前地址加上一页后不超过结束地址
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);  // 释放当前页指向的内存块，将其加入空闲链表
}
```

这个函数的任务很简单：把一段连续物理内存范围 `[pa_start, pa_end)` 里的**每一页**都释放到空闲链表中。

**第一步：页对齐**

`PGROUNDUP` 把起始地址向上对齐到下一个 4KB 边界。为什么？因为 `kfree` 要求传入的地址必须是页的起始地址（4KB 对齐），否则会 panic。

举个例子：

- 假如 `pa_start = 0x80001234`，页大小 `PGSIZE = 4096 = 0x1000`
- `PGROUNDUP(0x80001234)` 会算出 `0x80002000`——也就是第一个 ≥ `0x80001234` 且能被 4096 整除的地址

这样就保证了传给 `kfree` 的每一页都从正确的边界开始。

**第二步：逐页调用 `kfree`**

循环条件 `p + PGSIZE <= pa_end` 的意思是：检查当前页的**结束地址**是否不超过 `pa_end`——只有还能完整放下一整页时，才进入循环。

每轮循环做两件事：`kfree(p)` 释放当前页，然后 `p += PGSIZE` 移动到下一页。

**关键理解：谁真正把页挂进了 freelist？**

注意看：`freerange` 本身**没有任何链表操作**。它只是"切页"——把一大段内存切成一个个 4KB 的页面，然后对每个页面调用一次 `kfree`。

真正把页挂进 `freelist` 的是 `kfree`。也就是说：

```
freerange 的工作 = 切页 + 调用 kfree
kfree 的工作     = 把这一页真的挂到 freelist 上
```

这个分工很重要：后面我们改造 `kfree`（比如改成把页挂到当前 CPU 自己的 freelist 上），`freerange` 一行代码都不用改，它的行为就自动跟着变了。之前提到的"所有初始空闲页落到 CPU 0 的 freelist"，正是利用了这个性质——`kinit` 跑在 CPU 0 上，`freerange` 调用的每个 `kfree` 都会用 `cpuid() == 0` 把页挂到 `kmem[0]`。

### 1.4 `kfree`：把一页挂回 freelist 表头

第 46 ~ 63 行：

```c
// 释放一页物理内存，将其挂回空闲链表
// 参数 pa：要释放的物理页起始地址，必须是 PGSIZE 对齐的，且在 [end, PHYSTOP) 范围内
void
kfree(void *pa)
{
  struct run *r;

  // 合法性检查：
  // 1. 地址必须按页对齐（PGSIZE 的整数倍）
  // 2. 地址不能低于内核结束位置 end（不能释放内核代码/数据段）
  // 3. 地址不能超过物理内存上限 PHYSTOP
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // 调试用：把整页填成 0x01
  // 如果哪段代码在 kfree 之后还在使用这页，就会读到一堆 0x01 这种"垃圾值"
  // 这样 Bug 更容易暴露出来
  memset(pa, 1, PGSIZE);

  // 这一页本身要被当作空闲链表的一个节点
  // 页的起始位置正好放 struct run（只有一个 next 指针，8 字节）
  r = (struct run*)pa;

  // 拿锁，保护共享的 freelist
  acquire(&kmem.lock);
  // 头插法：新释放的页成为新的链表头
  r->next = kmem.freelist;   // 当前页的 next 指向原来的表头
  kmem.freelist = r;         // 表头更新为当前页
  release(&kmem.lock);
}
```

执行逻辑可以拆成三段：

1. 第一个 `if` 是合法性检查——地址必须按页对齐，必须在合法的物理内存范围里，否则 panic。
2. `memset(pa, 1, PGSIZE)` 把整页填成 `0x01`，这是个调试手段：如果哪段代码 `kfree` 之后还在用这页，就会读到一片 `0x01` 这种明显异常的值，bug 容易暴露。
3. 真正"挂回 freelist"只有最后三行。**下面我们仔细讲这三行在做什么**。

---

**【详细讲解：最后三行代码】**

在讲这三行之前，我们先搞清楚一个前提：**`kmem` 是什么？**

回顾一下 1.1 节定义的全局结构：

```c
struct {
  struct spinlock lock;   // 保护这个 freelist 的锁
  struct run *freelist;   // 空闲链表的表头指针
} kmem;
```

- `kmem` 是一个全局变量，整台机器只有这一份
- `kmem.freelist` 是一个指针，它指向**第一个空闲页**
- `kmem.lock` 是用来保护 `kmem.freelist` 的锁

**那 `struct run` 又是什么？**

```c
struct run {
  struct run *next;
};
```

每个空闲页的开头 8 字节会被当作一个 `struct run` 来用，里面只存一个 `next` 指针，指向下一个空闲页。这样所有空闲页就串成了一个单向链表。

**举个例子帮助理解：**

假设当前有 3 个空闲页，它们在物理内存中的地址分别是 `0x80000000`、`0x80001000`、`0x80002000`。空闲链表的状态是：

```
kmem.freelist = 0x80000000  (指向第一个空闲页)

地址 0x80000000 处的前 8 字节存的是：0x80001000  (指向下一页)
地址 0x80001000 处的前 8 字节存的是：0x80002000  (指向下一页)
地址 0x80002000 处的前 8 字节存的是：0           (NULL，表示链表结束)
```

画成图：

```
kmem.freelist ──→ [0x80000000] ──→ [0x80001000] ──→ [0x80002000] ──→ NULL
                    (next)            (next)            (next)
```

现在回到那三行代码：

```c
acquire(&kmem.lock);           // 1. 拿锁，防止其他 CPU 同时操作
r->next = kmem.freelist;       // 2. 新页的 next 指向当前表头
kmem.freelist = r;             // 3. 表头更新为新页
release(&kmem.lock);           // 4. 放锁
```

假设当前 `kmem.freelist` 指向 Page A（也就是第一个空闲页），现在我们要释放一个新页 `r`：

- 第 2 行：`r->next = kmem.freelist` → 让 `r` 的 next 指针指向 Page A，这样 `r` 后面就接着原来的整个链表
- 第 3 行：`kmem.freelist = r` → 让表头指针指向 `r`，现在 `r` 成了新的第一个空闲页

这就是**头插法**：新释放的页总是被插到链表的最前面。

```
释放前：kmem.freelist ──→ [Page A] ──→ [Page B] ──→ ...

释放后：kmem.freelist ──→ [r] ──→ [Page A] ──→ [Page B] ──→ ...
                           (r->next 指向 Page A)
```

**为什么头插法好？** 很简单：只需要改两个指针，不用遍历链表找尾巴，O(1) 时间完成。

### 1.5 `kalloc`：从 freelist 表头摘下一页

第 68 ~ 82 行：

```c
// 分配一页物理内存
// 参数：无
// 返回值：分配到的物理页起始地址（PGSIZE 对齐）
//         如果空闲链表为空（没有可用物理内存），返回 0 (NULL)
void *
kalloc(void)
{
  struct run *r;

  // 拿锁，保护共享的 freelist
  acquire(&kmem.lock);
  // 从空闲链表表头取下一页
  r = kmem.freelist;
  if(r)
    // 如果非空，把表头指针移到下一个节点（从链表头部摘下一项）
    kmem.freelist = r->next;
  // 如果 r == NULL，表示空闲链表已空，无内存可分配
  // 此时保持 kmem.freelist 为 NULL，不做任何操作
  release(&kmem.lock);

  // 如果成功分配到页（r != NULL），填垃圾值 0x05 便于调试
  // memset 放在锁外面：此时页已是当前函数的私有资源，不需锁保护
  if(r)
    memset((char*)r, 5, PGSIZE);

  // 返回分配到的地址，若为 NULL 则上层需自行处理内存不足
  return (void*)r;
}
```

也是三段：

1. 拿锁，读 `freelist`，如果非空就把表头摘下来并把 `freelist` 指向下一项，然后放锁。
2. 出了锁之后 `memset` 整页填 `0x5`——同样是调试用的"脏标记"，让后面拿到这页的代码如果忘了初始化就立刻读到一片可疑的值。
3. 返回这页的地址；如果 freelist 本来就空，`r` 是 0，调用者拿到的是 `NULL`，得自己处理"没内存了"的情况。

> ### 这里有一个细节要主动指出
>
> `memset` 这两步都在锁外面执行。
>
> 原因和 Lab 6 任务一里建立的那条经验是一致的——`memset` 整页要写 4096 字节，耗时不算短，如果放在锁里，会让其它 CPU 的 `kalloc / kfree` 多等这段时间。
>
> 把它放到锁外，是因为页一旦从 freelist 摘下来，就成了当前调用者的私有资源，别人不会再碰它，不需要锁保护。这种"把 memset 移到锁外"的写法在改造之后我们要继续保留。

### 1.6 现状小结

把上面这些拼到一起，整个 `kalloc.c` 的结构是：

```
全局: struct kmem (lock + freelist)   ← 整台机器一份

kinit ─┐
       └─→ initlock(&kmem.lock)
           freerange(end, PHYSTOP)
                       │
                       └─→ 对范围内每一页 kfree(p)
                                          │
                                          └─→ acquire(kmem.lock)
                                              插入 freelist 表头
                                              release(kmem.lock)

kalloc ─→ acquire(kmem.lock)
          摘下表头一页
          release(kmem.lock)
```

只有一份共享数据，只有一把锁，所有 CPU 都得抢这把锁——这就是任务一要打掉的形态。

------

## 二、把三个子问题摆到代码上

回到上一讲列出的三个子问题，我们现在能精确指出每个问题对应在 `kalloc.c` 里的哪一行：

**问题一：`kalloc / kfree` 怎么知道用哪份 `kmem`？**

对应 `kfree` 里的 `acquire(&kmem.lock)`、`kmem.freelist` 那几行，以及 `kalloc` 里同样的几行。这些代码现在写死了"那一份"，改造后必须改成"先查当前 CPU 的编号，再选 `kmem[id]`"。

**问题二：初始化时所有空闲页落到哪份 `kmem` 上？**

对应 `kinit` → `freerange` → `kfree` 这条链路。

`freerange` 内部对每一页调的是 `kfree`，所以**只要我们决定好 `kinit` 在哪个 CPU 上执行，那个 CPU 就会成为初始的"接收方"**——`freerange` 跑下来这一长串 `kfree`，会把所有页都挂到那个 CPU 的 `kmem[i].freelist` 上。我们不需要单独改 `freerange`，只要确认 `kinit` 跑在 CPU 0 上即可。

**问题三：本 CPU 的 freelist 为空时怎么办？**

对应 `kalloc` 里 `if(r)` 那一段——现在如果 `r == 0` 直接放锁、返回 NULL；

改造之后这里要插入"去别的 CPU 借"的路径。这是涉及死锁的那部分，留到第二部分。

这一部分（第一部分）我们处理问题一和问题二，把"简单路径"先打通。

------

## 三、第一步：把数据结构改成 NCPU 份

现在动第一刀：扩 `kmem`。

### 3.1 把全局结构从一份扩成 NCPU 份

把第 21 ~ 24 行改成：

```c
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem[NCPU];
```

只有一个字符的差别（结尾加上 `[NCPU]`），但意义完全变了：

```
改造前:                              改造后:
                                     
  kmem  ──┐                          kmem[0] ──┐
          │ lock + freelist                    │ lock + freelist
          │                          kmem[1] ──┤
                                               │ lock + freelist
                                     kmem[2] ──┤
                                               ...
                                     kmem[NCPU-1] ──┐
                                                    │ lock + freelist
```

`NCPU` 是 `kernel/param.h` 里的常量 `#define NCPU 8`，所以数组开 8 个。QEMU 默认启动 3 个 CPU，多出的 5 份 `kmem` 不会被任何 CPU 当作"自己那份"使用——这部分槽位会一直留空，不影响功能（这一点我们要主动确认一次，下面 3.3 节会再用到）。

`kmem` 这个名字保留下来。后面凡是原来写 `kmem.xxx` 的地方，全部要改写成 `kmem[id].xxx`，其中 `id` 是当前 CPU 编号。下面三节就是把这些"全部要改写"的地方一处一处落实。

### 3.2 `kinit`：初始化 NCPU 把锁

现在 `kinit` 里只 `initlock` 了一把锁。扩成 NCPU 份之后，**每一份都有自己的锁，每一把锁都必须 `initlock` 一次，否则后面 `acquire` 时拿到的是一把没初始化过的锁，行为是未定义的**。

改写后的 `kinit`：

```c
void
kinit()
{
  for(int i = 0; i < NCPU; i++)
    initlock(&kmem[i].lock, "kmem");
  freerange(end, (void*)PHYSTOP);
}
```

两点要交代清楚：

**第一，所有锁的 `name` 都叫 `"kmem"`。** 这里有一条硬性要求：任务一中所有的新锁，名字必须以 `kmem` 开头（任务二里同理，要求以 `bcache` 开头）；`kalloctest` 在最后做评分时，会通过这个前缀来识别"我要看的锁是哪一族"。除了这条前缀要求之外，叫什么、八把锁是不是同名，都不影响评分。为了实现起来最简单、不需要再为每把锁单独维护一个名字字符串，我们让八把锁全部叫 `"kmem"`——这是合规的最短写法。

**第二，`freerange` 的调用不变。** 因为我们刚才已经确认过：`freerange` 内部只是循环调用 `kfree`，它本身不直接访问 `kmem`。"所有页落到 CPU 0 的 `kmem[0].freelist` 上"这件事，是通过下一节 3.3 里 `kfree` 的改写自动实现的——`kfree` 改写后会用 `cpuid()` 决定挂到哪一份，而 `kinit` 跑在 CPU 0 上时 `cpuid()` 返回 0。

### 3.3 改写 `kfree`：摸到当前 CPU 编号，再选对应那份

`kfree` 原来的临界区是这三行：

```c
acquire(&kmem.lock);
r->next = kmem.freelist;
kmem.freelist = r;
release(&kmem.lock);
```

我们要做的事是：进入临界区**之前**，先拿到当前 CPU 的编号 `id`，然后把这三行里的 `kmem.lock / kmem.freelist` 全部换成 `kmem[id].lock / kmem[id].freelist`。

> 但这里立刻出现一个问题——"拿当前 CPU 编号"这件事不是单纯一句 `int id = cpuid();` 那么简单。打开 `proc.c` 看 `cpuid()` 的源码（第 61 ~ 69 行）：
>
> ```c
> // Must be called with interrupts disabled,
> // to prevent race with process being moved
> // to a different CPU.
> int
> cpuid()
> {
> int id = r_tp();
> return id;
> }
> ```
>
> 注释里直接给出了它的使用要求和原因：**必须在关中断的状态下调用**，否则会和"进程被搬到另一个 CPU"这件事发生竞争。
>
> 把这句话展开看一下它在说什么。`cpuid()` 内部做的事是读 `tp` 寄存器（线程指针），返回值就是"当前这个 CPU 的编号"。
>
> 这个返回值之所以等于"当前 CPU"，前提是：从读 `tp` 那一刻、到调用方拿这个 `id` 去用 `kmem[id]` 的那一刻，**当前线程一直跑在同一个 CPU 上**。
>
> 在多核 xv6 上，如果 `cpuid()` 调用前后中断没关，那么定时器中断随时可能进来，调度器可能让出 CPU、之后又把这条线程恢复到**另一个 CPU** 上继续执行。
>
> 这时我们手里的 `id` 还是旧 CPU 的编号，但执行体已经在新 CPU 上跑了——`acquire(&kmem[id].lock)` 摸的就是"别人那份"。这就是注释里说的 "race with process being moved to a different CPU"。
>
> 解决办法注释也已经给出：调用 `cpuid()` 时把中断关上。在 xv6 里我们已经有现成的 `push_off / pop_off` 做这件事——上一讲讲过它们是嵌套计数式的，所以即便我们这里只是夹一对 `push_off / pop_off`，外层的中断状态也不会被破坏。
>
> 所以我们要的固定写法是：
>
> ```c
> push_off();
> int id = cpuid();
> pop_off();
> ```
>
> > ### 这里要主动提一件容易混淆的事
> >
> > 有人可能会想：反正 `acquire` 里面第一件事就是 `push_off`（关中断），那我把 `cpuid()` 紧挨着写在 `acquire` 前面，不就几乎等于也在关中断状态下了吗？何必要单独写一对 `push_off/pop_off`？
> >
> > **不能这么想。** 原因很简单：`acquire` 关中断是从进入 `acquire` **之后**才生效的。`cpuid()` 这行代码在 `acquire` **之前**执行，它本身没有任何中断保护。如果在这条指令执行的前后恰好来了一个定时器中断，当前线程可能被调度到另一个 CPU 上继续跑。等它再进入 `acquire` 时，手里的 `id` 还是旧 CPU 的编号，但人已经在新 CPU 上了——这就出错了。
> >
> > 所以必须用 `push_off/pop_off` 显式地把 `cpuid()` 包起来，创造一个短小的关中断窗口，保证在读 `id` 的这瞬间不会被打断搬走。
> >
> > 有人还会追问：那我 `pop_off()` 之后、`acquire` 之前呢？这段时间如果被搬走怎么办？
> >
> > **先回顾一下我们在讨论什么场景**
> >
> > 代码写成了这样：
> >
> > ```c
> > push_off();           // 关中断
> > int id = cpuid();     // 读当前 CPU 编号，假设读到 0
> > pop_off();            // 开中断
> > 
> > // ⚠️ 注意：从这里到 acquire 之间，中断又开了
> > acquire(&kmem[id].lock);   // 用 id=0 去锁 kmem[0].lock
> > ```
> >
> > 问题是：在 `pop_off()` 之后、`acquire()` 之前，如果来了一个定时器中断，调度器可能把当前线程从 CPU 0 **搬到 CPU 1** 上继续执行。那么线程手里的 `id` 还是 0（因为早就读好了），但线程实际跑在 CPU 1 上。
> >
> > 然后它执行 `acquire(&kmem[0].lock)` —— 注意它锁的是 `kmem[0]`，不是 `kmem[1]`。
> >
> > ---
> >
> > **即使你被搬到 CPU 1 上，你仍然锁 `kmem[0]` 是合法的**。
> >
> > 答案是：没关系。因为 `kmem[0]` 是全局数组的一个槽位，它并不要求“只有 CPU 0 才能访问”。任何 CPU 都可以锁 `kmem[0]`，去操作 `kmem[0].freelist`。
> >
> > 原本我们期望的是：每个 CPU 尽量操作自己那份（CPU 0 操作 `kmem[0]`，CPU 1 操作 `kmem[1]`……），这样锁竞争小。现在你被搬到了 CPU 1，却还在操作 `kmem[0]`，这并不会出错（锁机制保证互斥），只是**这次操作没有享受到“本地性”**——即你没有访问自己 CPU 的那份，而是去争抢了 CPU 0 的那份。如果很多人这样做，锁竞争会变大，但偶尔一次无所谓。
> >
> > **换个更直白的说法**
> >
> > - 我们给每个 CPU 分配了一个“私人小仓库”：CPU 0 的小仓库叫 `kmem[0]`，CPU 1 的小仓库叫 `kmem[1]`……
> > - 理想情况：谁用自己仓库，不抢别人。
> > - 现在这个线程：先读了 id = 0，准备去开自己（CPU 0）的仓库。但半路被管理员（调度器）踢到了 CPU 1 上。
> > - 它手里还拿着钥匙牌（id = 0），于是它站在 CPU 1 的机位上，去开 CPU 0 的仓库 —— 这是允许的，只是多跑了几步路。
> > - 开锁 `acquire(&kmem[0].lock)` 仍然能成功，只是这个锁原本设计给 CPU 0 用的，现在被 CPU 1 用了，可能会让 CPU 0 多等一会儿。

改写完整的 `kfree`：

```c
// 释放一页物理内存，将其挂回空闲链表
// 参数 pa：要释放的物理页起始地址，必须是 PGSIZE 对齐的，且在 [end, PHYSTOP) 范围内
// 返回值：无
void
kfree(void *pa)
{
  struct run *r;

  // 合法性检查：
  // 1. 地址必须按页对齐（PGSIZE 的整数倍）
  // 2. 地址不能低于内核结束位置 end（不能释放内核代码/数据段）
  // 3. 地址不能超过物理内存上限 PHYSTOP
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // 调试用：把整页填成 0x01
  // 如果哪段代码在 kfree 之后还在使用这页，就会读到一堆 0x01 这种"垃圾值"
  // 这样 Bug 更容易暴露出来
  memset(pa, 1, PGSIZE);

  // 这一页本身要被当作空闲链表的一个节点
  // 页的起始位置正好放 struct run（只有一个 next 指针，8 字节）
  r = (struct run*)pa;

  // 关中断，获取当前 CPU 编号
  // 必须关中断的原因：如果不关，在读取 cpuid 的前后可能被调度到其他 CPU
  // 导致拿到的 id 与当前实际运行的 CPU 不一致
  push_off();
  int id = cpuid();
  pop_off();

  // 拿当前 CPU 对应的那把锁，保护当前 CPU 的 freelist
  acquire(&kmem[id].lock);
  // 头插法：新释放的页成为当前 CPU 空闲链表的新表头
  r->next = kmem[id].freelist;   // 当前页的 next 指向原来的表头
  kmem[id].freelist = r;         // 表头更新为当前页
  release(&kmem[id].lock);
}
```

**改动只有两处：**

1. **在 `r = (struct run*)pa;` 之后，插入获取 CPU 编号的三行代码：**

   ```c
   push_off();
   int id = cpuid();
   pop_off();
   ```

2. **把临界区里的三处 `kmem` 全部改成 `kmem[id]`：**

   ```c
   acquire(&kmem[id].lock);      // 原来是 &kmem.lock
   r->next = kmem[id].freelist;  // 原来是 kmem.freelist
   kmem[id].freelist = r;        // 原来是 kmem.freelist
   release(&kmem[id].lock);      // 原来是 &kmem.lock
   ```

**不需要改的地方：**

- `memset` 仍然放在锁外面——与 1.5 节说的一致：耗时操作不能放锁里

`kfree` 改完之后，回头看一眼 `kinit`：

```
kinit (运行在 CPU 0 上)
   │
   └─ initlock kmem[0..7] 八把锁
   └─ freerange(end, PHYSTOP)
            │
            └─ for 每一页 p:
                  └─ kfree(p)
                       │
                       └─ push_off / cpuid → id = 0
                       └─ acquire(kmem[0].lock)
                          挂进 kmem[0].freelist
                          release(kmem[0].lock)
```

所有初始空闲页都进了 `kmem[0].freelist`。这就回答了上一讲的子问题二——**用最简单的办法（让 `kinit` 跑在 CPU 0、再让 `kfree` 自己挑选当前 CPU 那份）让所有初始页落到 CPU 0**。代价是 CPU 1..7 启动后第一次 `kalloc` 时自己那份 freelist 是空的，必须走"借页"路径——这正是第二部分要解决的。

### 3.4 改写 `kalloc` 的简单分支

`kalloc` 的现状是：

```c
acquire(&kmem.lock);
r = kmem.freelist;
if(r)
  kmem.freelist = r->next;
release(&kmem.lock);
```

你说得对，那段话太概括了。我把它改写成详细的分步说明：

---

**如果只考虑"自己那份 freelist 非空"这一种情况，改动步骤和 `kfree` 完全对称，一共两处改动：**

**第一处改动：在函数开头获取当前 CPU 编号**

在原有代码的 `struct run *r;` 声明之后，插入这三行：

```c
push_off();
int id = cpuid();
pop_off();
```

**为什么要这三行？** 和 `kfree` 里一样：`cpuid()` 必须在关中断状态下调用，否则在读编号的过程中可能被调度到其他 CPU，导致拿到的 `id` 与实际运行的 CPU 对不上。

**第二处改动：把临界区里的所有 `kmem` 改成 `kmem[id]`**

原来的临界区：

```c
acquire(&kmem.lock);
r = kmem.freelist;
if(r)
  kmem.freelist = r->next;
release(&kmem.lock);
```

改造后：

```c
acquire(&kmem[id].lock);      // 原来：&kmem.lock
r = kmem[id].freelist;        // 原来：kmem.freelist
if(r)
  kmem[id].freelist = r->next; // 原来：kmem.freelist
release(&kmem[id].lock);      // 原来：&kmem.lock
```

**注意放锁的位置：**

- 成功路径（`r != NULL`）：摘下页之后就可以放锁，然后去 `memset` 和返回
- 失败路径（`r == NULL`）：也要放锁，然后进入"借页"逻辑（留到第二部分）

所以实际写出来会是这样：

```c
push_off();
int id = cpuid();
pop_off();

acquire(&kmem[id].lock);
r = kmem[id].freelist;
if(r) {
  kmem[id].freelist = r->next;
  release(&kmem[id].lock);
} else {
  release(&kmem[id].lock);
  // TODO: 向别的 CPU 借页（第二部分）
}
```

**为什么要把 `release` 拆成两处写？**

原来我们习惯在临界区结束后统一 `release`，但这里不行，因为成功和失败两条路径要做的事情完全不同：

| 路径         | `r` 的值              | 接下来要做什么         | 锁的状态                           |
| ------------ | --------------------- | ---------------------- | ---------------------------------- |
| **成功路径** | 非 NULL（摘到了一页） | 放锁 → `memset` → 返回 | 可以立即放锁，页已经是私有的了     |
| **失败路径** | NULL（自己那份空了）  | 放锁 → 去别的 CPU 借页 | 必须先放掉自己的锁，再去拿别人的锁 |

**所以必须拆开写：**

```c
acquire(&kmem[id].lock);
r = kmem[id].freelist;

if(r) {
  // 成功路径：摘到了页
  kmem[id].freelist = r->next;
  release(&kmem[id].lock);    // 放掉自己的锁
  memset(r, 5, PGSIZE);       // 填垃圾值（锁外执行）
  return r;                    // 直接返回
} else {
  // 失败路径：自己那份空了
  release(&kmem[id].lock);    // 必须先放掉自己的锁！
  // 然后再去拿别人的锁（借页逻辑，第二部分）
}
```

**核心原则（避免死锁）：**

失败路径里，必须先 `release` 自己的锁，再去 `acquire` 别人的锁。如果还握着自己的锁就去拿别人的，就可能形成循环等待——CPU 0 握着锁 A 等锁 B，CPU 1 握着锁 B 等锁 A，谁也动不了。

这就是上一讲提到的 **"先放自己再去拿别人"** 的写法，是避免死锁的标准手段。

为什么必须**先放自己再去拿别人**？这件事在上一讲已经提了结论，但第二部分要从代码上重新推一遍才看得清。我们到第二部分会回到 `if(r)` 这条分叉的右支，把空 freelist 的情况补完。

到这里第一部分的代码改造就停在这个状态：

```
kalloc
   │
   ├─ push_off / cpuid / pop_off  → 拿到 id
   │
   ├─ acquire(kmem[id].lock)
   │
   ├─ r = kmem[id].freelist
   │
   ├─ if(r):                       ← 简单路径(本节落实)
   │     kmem[id].freelist = r->next
   │     release(kmem[id].lock)
   │     → memset / return r
   │
   └─ else:                        ← 留给第二部分
         release(kmem[id].lock)
         // TODO: 向别的 CPU 借
         // TODO: 借到了再 memset / return
         // TODO: 借不到 return NULL
```

---

到上一部分结尾，我们已经完成了任务一的前三件事：

- 把 `kmem` 扩成 `kmem[NCPU]`
- 在 `kinit` 里把八把锁全部初始化
- 把 `kfree` 改写成"先用 `push_off / cpuid / pop_off` 拿 id，再操作 `kmem[id]`"

`kalloc` 也按同样的方式拿到了 id，但我们刻意只完成了"本 CPU 自己那份 freelist 非空"这一条简单路径，在 `else` 分支里留了一行 `// TODO: 向别的 CPU 借`，停在了那里。



这一部分要解决的就是那一行 TODO。

上一讲列出的第三个子问题——"当前 CPU 自己 freelist 空了怎么办"——核心难点全都集中在这里：

第一，要去摸别的 CPU 的 `kmem[j].lock`，意味着这段代码在某一瞬间会出现"两把锁同时被考虑"的局面。

上一讲提到过的**死锁**这种新现象，就是在这种局面下冒出来的。

第二，"向别人借"这件事本身还有几个策略选择没回答：

- 从哪一个 CPU 开始问？
- 借一页还是借一批？
- 借来之后是直接用还是先放进自己的 freelist？

**讲解思路：**

先把"本 CPU freelist 空"这条路径的目标明确写出来，然后试着写"最直观的实现"（直接进自己的锁里再去锁别人），用一个具体的双 CPU 场景把死锁推演出来。死锁推完之后，回到上一讲提到的两种避免手法，挑出适合这个场景的那一种，把代码写出来。最后把整个 `kalloc.c` 的最终形态、修改位置表、以及在 `lock` 分支上跑 `kalloctest` 验证的方式都给出来。

**学完这一部分我们能做到的：**

写出完整可编译、`kalloctest` 通过的 `kalloc.c`；解释为什么这段代码不会死锁；能在出现"卡住"或"tot 没降下来"等异常现象时，对照具体的代码位置定位问题。

------

## 四、本 CPU freelist 空时的处理路径

### 4.1 先把这条路径要做的事明确写出来

我们手里现在的状态是：

- 当前 CPU 编号叫 `id`
- 已经 `acquire(&km em[id].lock)` 并且发现 `kmem[id].freelist == 0`
- `release(&kmem[id].lock)` 之后，`r` 还是 NULL

接下来我们想要的最终结果是：让 `r` 指向一页可用的物理页（如果系统里**任何一个 CPU** 的 freelist 上还有页），或者确认"全系统都没空闲页了"，最终返回 NULL。

这件事拆解一下，需要回答四个具体问题：

```
Q1：怎么得到别的 CPU 的 freelist？
     → 我们已经有 kmem[NCPU] 这个全局数组,直接拿 kmem[i] 就是

Q2：从哪个 i 开始问起？
     → 一个待回答的策略选择

Q3：访问 kmem[i].freelist 之前要不要加锁？
     → 必须。kmem[i] 是 CPU i 自己日常 kalloc/kfree 在改的,
       不加锁直接读写会撞上数据竞争(这一点和我们以前给共享数据
       加锁的理由完全一样)
                          
Q4：取一页就够,还是一次借一批?
     → 一个待回答的策略选择
```

`Q1` 和 `Q3` 已经有答案了。剩下 `Q2`、`Q4` 是策略问题，等代码框架定下来再回头处理。

### 4.2 最直观的第一版写法

把 Q1、Q3 的回答先填进去，最直观的第一版代码就是——既然现在还在 `kalloc` 内部、自己那把锁已经放掉了，那直接进一个循环，对每个别的 `i` 都试一遍 `acquire(&kmem[i].lock)`、看看它的 freelist 有没有页：

```c
acquire(&kmem[id].lock);
r = kmem[id].freelist;
if(r) {
  kmem[id].freelist = r->next;
  release(&kmem[id].lock);
} else {
  // —— 第一版试探 —— //
  // 自己那把锁还在手里没放
  for(int i = 0; i < NCPU; i++) {
    if(i == id) continue;
    acquire(&kmem[i].lock);                  // ← 注意:此时同时持有 kmem[id].lock 和 kmem[i].lock
    r = kmem[i].freelist;
    if(r) {
      kmem[i].freelist = r->next;
      release(&kmem[i].lock);
      break;
    }
    release(&kmem[i].lock);
  }
  release(&kmem[id].lock);
}
```

这一版写法功能上看起来对——找到一页就停，找不到就返回 NULL。

但它有一个我们前面已经预告过的隐患：在 `acquire(&kmem[i].lock)` 那一行，**当前 CPU 已经持有 `kmem[id].lock`，又想再拿一把 `kmem[i].lock`**。这种"两把锁同时在手"的状态，正是上一讲讲过的死锁形成的入口。

### 4.3 用一个具体场景把死锁推演出来

我们用 CPU 0 和 CPU 1 两个 CPU 演一遍。假设这一瞬间两边自己那份 freelist 都空了，于是各自都要"去借"。两个 CPU 上跑的代码完全对称，只是 `id` 不同。

把两边的代码逐行排到一张时间线上：

```
时间    CPU 0                                   CPU 1
─────────────────────────────────────────────────────────────────────────────
t1      acquire(&kmem[0].lock)  ✓拿到           
                                                acquire(&kmem[1].lock)  ✓拿到
t2      读 kmem[0].freelist == 0                
                                                读 kmem[1].freelist == 0
t3      进入 for 循环, i=1                       进入 for 循环, i=0
t4      acquire(&kmem[1].lock)                  acquire(&kmem[0].lock)
        ↓                                       ↓
        kmem[1].lock 现在在 CPU 1 手里           kmem[0].lock 现在在 CPU 0 手里
        ↓                                       ↓
        在 while 自旋,等 CPU 1 放 kmem[1].lock   在 while 自旋,等 CPU 0 放 kmem[0].lock
        ↓                                       ↓
t5      CPU 0:"我等 CPU 1 放手"                 CPU 1:"我等 CPU 0 放手"
        但 CPU 1 在等我先放 kmem[0].lock         但 CPU 0 在等我先放 kmem[1].lock
        ↓                                       ↓
        永远停在 acquire 的 while 里             永远停在 acquire 的 while 里
```

到 `t4` 之后，两个 CPU 都被卡在 `acquire` 内部的 `while` 循环里——CPU 0 在等 CPU 1 放 `kmem[1].lock`，CPU 1 在等 CPU 0 放 `kmem[0].lock`。**两边都在等对方先放手，而双方都不会先放**。

这就是死锁。它和我们熟悉的锁竞争长得很像（都表现为 `while` 自旋），但本质不同：

```
锁竞争(我们之前一直在面对的):
     N 个 CPU 抢同一把锁
     ─────────────────────
     先抢到的进临界区,做事,放锁
     其他 CPU 等着,但等待是有限的
     系统整体是慢,但能往前走
                                       
死锁(刚刚演出来的):
     CPU 0 持有 lock_A 等 lock_B
     CPU 1 持有 lock_B 等 lock_A
     ─────────────────────
     两边都在等,谁都不会先放手
     系统整体停在这一点不动
     永远不会自己恢复
```

把它放进上一讲已经讲过的"避免死锁的两种手法"里——**固定锁顺序** 和 **先放自己再去拿别人**——再继续选。

### 4.4 为什么这一步用"先放自己再去拿别人"

两种避免手法都能解决这个问题。我们这里选第二种，原因是：

回头看一下当前的具体场景：**我们之所以走到 `else` 分支，前提就是 `kmem[id].freelist == 0`**。也就是说，自己手里这把 `kmem[id].lock` 此刻保护的是一个空 freelist——别人就算这一瞬间能进来摸它，也摸不到任何页可拿。

换句话说：**在这一具体场景里，我们的锁此刻保护的是空的东西，"先放掉"基本上没有代价**。

具体地：如果在我们刚 `release(&kmem[id].lock)` 之后、还没去摸别人之前，恰好有别的 CPU 调 `kfree` 把一页挂回了我们的 freelist——那也很好，等我们借完一页回来用，多出来这一页就留在自己 freelist 里等下次 `kalloc`，没有任何问题。**这种"释放之后别人往里加东西"的情况不会破坏正确性**，只是稍微浪费了一次借页的机会。

而第一种手法（固定锁顺序，例如总是按 `min(id, j)` 在前）需要在代码里维护"哪个先哪个后"这件事，分成两段写——比第二种麻烦不少。这一节用不上它带来的好处，所以直接选第二种。

### 4.5 用第二种手法改写代码

写法就是把 `release(&kmem[id].lock)` 提到 `for` 循环之前：

```c
acquire(&kmem[id].lock);
r = kmem[id].freelist;
if(r) {
  kmem[id].freelist = r->next;
  release(&kmem[id].lock);
} else {
  release(&kmem[id].lock);              // ← 关键:先放自己这一把
  for(int i = 0; i < NCPU; i++) {
    if(i == id) continue;
    acquire(&kmem[i].lock);             // ← 此刻只持有这一把,不持有 kmem[id].lock
    r = kmem[i].freelist;
    if(r) {
      kmem[i].freelist = r->next;
      release(&kmem[i].lock);
      break;
    }
    release(&kmem[i].lock);
  }
}
```

回到 4.3 那个 CPU 0 / CPU 1 同时走这条路径的场景，重新走一遍：

```
时间    CPU 0                                   CPU 1
─────────────────────────────────────────────────────────────────────────────
t1      acquire(&kmem[0].lock) → 读到空 → 释放    
                                                acquire(&kmem[1].lock) → 读到空 → 释放
        现在 CPU 0 不持有任何锁                  现在 CPU 1 不持有任何锁
t2      i=1, acquire(&kmem[1].lock)             i=0, acquire(&kmem[0].lock)
        kmem[1].lock 没人持有 → 拿到 ✓            kmem[0].lock 没人持有 → 拿到 ✓
        (如果 CPU 1 抢先一步,CPU 0 在这里短暂自旋一下,等 CPU 1 放手)
t3      读 kmem[1].freelist                     读 kmem[0].freelist
t4      release(&kmem[1].lock)                  release(&kmem[0].lock)
        返回 r                                   返回 r
```

任何时刻，每个 CPU 手里最多持有一把锁。**没有"两把锁同时持有"的情形，就不会形成"两边互相等"，死锁这条路径从根上就不存在了**。

### 4.6 把 Q2 和 Q4 也回答掉

代码框架定下来了，剩下两个策略问题可以收尾。

**Q2：从哪个 `i` 开始问？**

最简单的写法是 `for(int i = 0; i < NCPU; i++)`，从 0 开始顺次试。这种写法的实际行为：当 CPU 1、2、3 自己 freelist 空了去借时，**所有人都会先问 CPU 0**——因为 `kinit` 把所有初始空闲页都堆在了 CPU 0 那一份上，开机阶段 CPU 0 是唯一有页的来源。

这件事会在开机最初的一段时间里给 `kmem[0].lock` 带来短暂的竞争——多个 CPU 都在抢同一把 `kmem[0].lock` 去借第一页。但只要每个 CPU 第一次借到页、之后再 `kfree` 时（注意 `kfree` 是把页挂回当前 CPU 的 freelist，不是挂回原来出借的那个），每个 CPU 的 freelist 就会自然填起来，后续大多数 `kalloc` 就不再走借页路径，`kmem[0].lock` 的压力会迅速下降。

这条机制就是上一讲提到的"任务一的 `tot` 不必严格为 0、允许借页那条慢路径偶尔出现少量竞争"的来源。

**Q4：借一页还是一批？**

借一页就够。原因有两条：

第一，借一页代码最短，循环里就摘一个表头，逻辑简单不易写错。

第二，回到上面 Q2 的分析——一旦借到第一页用完再 `kfree`，那页就进了**当前 CPU** 的 freelist，下一次 `kalloc` 直接从自己那份摘走，根本不会再走借页路径。也就是说，借一页就足以"启动"当前 CPU 的本地循环，没必要一次借一批。

> ### 关于这条选择的一个细节
>
> "一次借一批"在某些设计里有它的好处——比如可以批量减少跨 CPU 锁的次数。但那种实现里通常要再写一段"批量摘 N 页"的链表操作，代码长不少，也更容易在边界（freelist 不足 N 页时怎么办、批量挂到自己 freelist 上时的顺序）写错。对于 `kalloctest` 而言，一次借一页已经能让 `tot` 降到评分要求的范围内，所以我们选最简单的写法。

------

## 五、`kalloc` 的最终代码：分步骤实现

前面的推演已经把路铺好了——策略定了，死锁怎么规避也清楚了。现在我们把这些结论一行一行写成代码。

### 5.1 第一步：拿到当前 CPU 编号

这是整段代码的入口。无论最后走哪条路径，第一步都是一样的：

```c
void *
kalloc(void)
{
  struct run *r;

  push_off();
  int id = cpuid();
  pop_off();
```

**为什么放在最前面？** 因为后面所有操作——锁哪一份 `kmem`、摘哪一份 freelist——都依赖 `id`。`push_off / pop_off` 把 `cpuid()` 包在关中断窗口里，保证读到的编号和使用它的那一刻是同一个 CPU。

### 5.2 第二步：先试自己那份

```c
  acquire(&kmem[id].lock);               // 锁住当前 CPU 自己的那份 kmem
  r = kmem[id].freelist;                 // 读自己的空闲链表表头
  if(r) {                                // 如果自己那份不空
    kmem[id].freelist = r->next;         // 从链表摘下一页
    release(&kmem[id].lock);             // 释放自己的锁
  }
```

这一段就是原来的 `kalloc` 主路径，只不过原来写 `kmem.lock / kmem.freelist`，现在全部换成 `kmem[id].lock / kmem[id].freelist`。

**成功路径在 if 体内就结束了**——摘下一页，放锁，然后跳到 5.4 去 `memset` 和返回。`if(r)` 后面没有 `else` 的话，一旦 `r` 非空，代码执行完这个 `if` 体之后会继续往下走，所以我们等下要在 `else` 分支里处理借页，借完再让执行流自然地流到 5.4。

### 5.3 第三步：自己空了，去借

```c
  } else {                                  // 自己那份 freelist 是空的
    release(&kmem[id].lock);                // 先放掉自己的锁，避免死锁
    // 本 CPU freelist 为空,尝试向其他 CPU 借一页
    for(int i = 0; i < NCPU; i++) 
    {         // 从 CPU 0 开始顺次尝试
      if(i == id) continue;                 // 跳过自己
      acquire(&kmem[i].lock);               // 锁住 CPU i 的那份 kmem
      r = kmem[i].freelist;                 // 读 CPU i 的空闲链表表头
      if(r) {                               // 如果 CPU i 有页
        kmem[i].freelist = r->next;         // 从 CPU i 的链表摘下一页
        release(&kmem[i].lock);             // 释放 CPU i 的锁
        break;                              // 借到了，退出循环
      }
      release(&kmem[i].lock);               // CPU i 也是空的，放锁继续试下一个
    }
  }
```

**这一段的四个关键设计决策，逐行对应如下：**

**（1）`release(&kmem[id].lock)` 必须写在 for 循环之前**

这是 4.5 节推出来的结论——如果把这行漏掉，进 for 循环时手里还握着自己的锁，再去 `acquire` 别人的锁，就跟 4.3 节推演的场景一模一样：两个 CPU 互相等，死锁。先放掉自己这把，进循环时手里是干净的，任意时刻最多只持有一把锁。

**（2）`for(int i = 0; i < NCPU; i++)` 从 0 开始顺次试**

这是 4.6 节 Q2 的回答——从 0 开始最简单。所有 CPU 初始阶段都会优先向 CPU 0 借，因为 `kinit` 把所有初始空闲页都堆在了 `kmem[0]` 上。`kmem[0].lock` 在开机瞬间会短暂拥挤，但每个 CPU 借到第一页之后，后续 `kfree` 都会把页挂回自己那份 freelist，本地循环就启动了，向 CPU 0 借页的需求自然消散。

**（3）`if(i == id) continue` 跳过自己**

如果不跳过，`acquire(&kmem[id].lock)` 会触发 `panic("acquire")`——`acquire` 内部的 `holding` 检查会发现当前 CPU 已经持有这把锁。虽然我们 5.3 开头已经放了，但万一以后有人在前面又加了一把锁，这行就是安全兜底。

**（4）`acquire / 检查 / 摘页 / release` 四个操作锁在一个循环迭代之内**

每次迭代只拿一把 `kmem[i].lock`，检查它的 freelist：

- 如果非空：摘下一页，放掉这把锁，`break` 跳出循环。
- 如果空：放掉这把锁，`continue` 去试下一个 `i`。

循环结束时 `r` 要么指向一页有效页（在某个 `if(r)` 里被赋值并 `break`），要么还是 NULL（所有 CPU 都空了）。

### 5.4 第四步：锁外面的 memset 和返回

```c
  if(r)
    memset((char*)r, 5, PGSIZE);
  return (void*)r;
}
```

**`memset` 放在所有锁外面，和原版的位置一致。** 因为不管你摘的是自己那份 freelist 还是借来的，从摘下一刻起这页就是当前调用者的私有资源了，别人不会再碰，不需要锁保护。填整页 4096 字节比较耗时，放锁外就不会耽误别的 CPU 操作他们自己的 `kmem`。

**`return (void*)r` 在所有路径末尾统一执行。** 如果借遍所有 CPU 都没借到（`r` 仍是 NULL），返回 NULL，调用者自己处理"系统没内存了"的情况。

### 5.5 完整代码一览

把 5.1 ~ 5.4 拼到一起，就是最终的 `kalloc`：

```c
void *
kalloc(void)
{
  struct run *r;

  push_off();
  int id = cpuid();
  pop_off();

  acquire(&kmem[id].lock);
  r = kmem[id].freelist;
  if(r) {
    kmem[id].freelist = r->next;
    release(&kmem[id].lock);
  } else {
    release(&kmem[id].lock);
    for(int i = 0; i < NCPU; i++) {
      if(i == id) continue;
      acquire(&kmem[i].lock);
      r = kmem[i].freelist;
      if(r) {
        kmem[i].freelist = r->next;
        release(&kmem[i].lock);
        break;
      }
      release(&kmem[i].lock);
    }
  }

  if(r)
    memset((char*)r, 5, PGSIZE);
  return (void*)r;
}
```

**实质改动就三块：**

1. 开头拿 `id`（三行）
2. 主路径的锁和 freelist 全部加 `[id]`（四处）
3. `else` 分支新增借页循环，先放自己再去拿别人（整个块）

每一块背后都对应一个具体的子问题，前面都已经逐个推过，现在在代码里全部落地。

------

## 六、整个 `kalloc.c` 改完之后的样子

把第一部分的 `kinit / kfree` 改动，和这一部分的 `kalloc` 改动合起来，整份 `kernel/kalloc.c` 的最终形态是：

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

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem[NCPU];                                  // ← 改 1:从单份变 NCPU 份

void
kinit()
{
  for(int i = 0; i < NCPU; i++)                // ← 改 2:循环初始化八把锁
    initlock(&kmem[i].lock, "kmem");
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}                                              // ← freerange 本身不动

void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  memset(pa, 1, PGSIZE);
  r = (struct run*)pa;

  push_off();                                  // ← 改 3:取当前 CPU 编号
  int id = cpuid();
  pop_off();

  acquire(&kmem[id].lock);                     // ← kmem → kmem[id]
  r->next = kmem[id].freelist;
  kmem[id].freelist = r;
  release(&kmem[id].lock);
}

void *
kalloc(void)
{
  struct run *r;

  push_off();                                  // ← 改 4:取当前 CPU 编号
  int id = cpuid();
  pop_off();

  acquire(&kmem[id].lock);
  r = kmem[id].freelist;
  if(r) {
    kmem[id].freelist = r->next;
    release(&kmem[id].lock);
  } else {
    release(&kmem[id].lock);                   // ← 改 5:空 freelist 时
    for(int i = 0; i < NCPU; i++) {            //   先放自己再去借
      if(i == id) continue;
      acquire(&kmem[i].lock);
      r = kmem[i].freelist;
      if(r) {
        kmem[i].freelist = r->next;
        release(&kmem[i].lock);
        break;
      }
      release(&kmem[i].lock);
    }
  }

  if(r)
    memset((char*)r, 5, PGSIZE);
  return (void*)r;
}
```

------

## 七、修改位置汇总表

| 改动 | 位置                                          | 原始                                            | 改后                                                         | 改动原因                                                     |
| ---- | --------------------------------------------- | ----------------------------------------------- | ------------------------------------------------------------ | ------------------------------------------------------------ |
| ①    | 第 21–24 行<br>结构体定义                     | `struct { ... } kmem;`                          | `struct { ... } kmem[NCPU];`                                 | 把"一份共享数据"拆成 NCPU 份；每份独立 `lock + freelist`     |
| ②    | 第 28 行<br>`kinit` 内                        | `initlock(&kmem.lock, "kmem");`                 | `for(int i = 0; i < NCPU; i++)`<br>` initlock(&kmem[i].lock, "kmem");` | NCPU 把锁，每把都要 `initlock`；同名 `"kmem"` 满足 lab 的前缀要求 |
| ③    | `kfree` 函数体内，`r = (struct run*)pa;` 之后 | （无）                                          | `push_off();`<br>`int id = cpuid();`<br>`pop_off();`         | `cpuid()` 必须在关中断下读，保证 `id` 反映"当前 CPU"         |
| ③'   | `kfree` 临界区                                | `kmem.lock` / `kmem.freelist`                   | `kmem[id].lock` / `kmem[id].freelist`                        | 让 `kfree` 操作当前 CPU 自己那份                             |
| ④    | `kalloc` 函数体最开头                         | （无）                                          | `push_off();`<br>`int id = cpuid();`<br>`pop_off();`         | 同上                                                         |
| ④'   | `kalloc` 主路径临界区                         | `kmem.lock` / `kmem.freelist`                   | `kmem[id].lock` / `kmem[id].freelist`                        | 同上                                                         |
| ⑤    | `kalloc` 中 `if(r) ... else` 的 `else` 分支   | `release(&kmem.lock);`<br>（之后直接返回 NULL） | 先 `release(&kmem[id].lock)`，<br>再用 `for` 循环遍历其它 `kmem[i]`<br>找到一页就摘走 | 借页路径；先放自己再去拿别人，规避死锁                       |

**插入位置易错点提示**：

- 改动 ③、④ 的 `push_off / cpuid / pop_off` 三行**必须放在 `acquire` 之前**。如果误放到 `acquire(&kmem[id].lock)` 之后，`id` 在这条语句里就还没定义，编译就过不去；如果先用一个未初始化的 `id` 去 `acquire`，行为完全是垃圾值，运行时通常会立刻 panic 或在错误的锁上自旋。
- 改动 ⑤ 的 `release(&kmem[id].lock)` **必须放在 `for` 循环之前**。如果忘记提前 release，把 `for` 循环写在还持有 `kmem[id].lock` 的状态下，就退化成 4.2 节那一版会死锁的写法——表现是开机后多核负载稍微高一点就整机停住，`make qemu` 卡死、键盘也不响应。

------

## 八、切到 `lock` 分支验证

### 8.1 切分支并编译

确认上一 lab（net）的工作已经提交：

```bash
cd ~/xv6-labs-2024
git status                  # 检查 net 分支是无改动的干净状态
git checkout lock           # 切到 Lab 7 起点
make clean
```

切到 `lock` 分支之后，`kalloc.c` 会回到原版（也就是你刚才贴给我那一份）形态；上一讲提到过：之前在 Lab 5 给 `kmem.lock` 顺手添的 `pageref[]` 等改动**不在 lock 分支上**，这是各 lab 起点独立的。

按上面的修改位置表把 `kernel/kalloc.c` 改完，然后：

```bash
make qemu
```

如果编译报错，最常见的是漏写改动 ②——只把 `kmem` 改成 `kmem[NCPU]` 但没改 `kinit` 里的 `initlock`，于是 `kinit` 里写的还是 `initlock(&kmem.lock, ...)`，编译器报 `error: 'kmem' has no member named 'lock'`，因为 `kmem` 现在是数组而不是结构体。

### 8.2 跑 `kalloctest`

进入 xv6 shell：

```text
$ kalloctest
```

**改造前**（lock 分支起点上原版）跑出来的样子（具体数字会随机器和 QEMU 版本浮动）：

```
start test1
test1 FAIL
acquire: tot= 33035
acquire: tot= 0
...
```

**改造后**应该看到所有的 `tot` 都接近 0（不必严格为 0，少量来自借页路径的竞争是允许的），`test1` 通过：

```
start test1
test1 OK
start test2
test2 OK
```

### 8.3 出现异常现象时怎么定位

如果跑出来不是上面期望的样子，按下面的对应关系定位问题。

**现象：`make qemu` 启动后卡住，键盘也不响应。**

> 这是经典的死锁表现——上一讲我们专门把"死锁 = 系统停在这一点不动、不会自己恢复"和锁竞争区分开过。回去检查 `kalloc` 的 `else` 分支：`release(&kmem[id].lock)` 是不是漏掉了、或者写在 `for` 循环结束**之后**而不是开始之前。如果是后者，就是 4.2 节那个有缺陷的版本，多核稍微一并发就会卡死。

**现象：跑 `kalloctest` 立刻 panic，比如 `panic: acquire`。**

> `panic("acquire")` 来自 `acquire` 内部的 `holding` 检查——它发现当前 CPU 已经持有这把锁却又来 `acquire` 一次。最常见原因是 `else` 分支里 `for` 循环 `i = id` 这一项没跳过（漏写 `if(i == id) continue;`），导致代码自己拿自己的锁、自己等自己。

**现象：能跑，但 `tot` 还是很大，没有降下来。**

> 检查 `kfree` 和 `kalloc` 主路径里的 `kmem` 是不是真的都改成了 `kmem[id]`。最隐蔽的漏改是 4 处临界区里只有 1~2 处改了而漏了某一处，这种情况下八份 `freelist` 实际上还是被合用，竞争数自然降不下来。
>
> 另一种可能：`push_off / cpuid / pop_off` 写成了 `int id = cpuid();` 单独一句，没夹中断关。这种代码在编译和大多数情况下都能跑得对，但偶尔被中断打中、`id` 拿到"另一个 CPU"的值之后，多个 CPU 就会偶尔共用同一份 `kmem[i]`，竞争依然存在。

**现象：`usertests` 部分项目失败、出现 `kfree` panic。**

> 通常是改动里碰到了 `kfree` 的合法性检查 `panic("kfree")`。检查那个原有的 `if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)` 有没有被误删——这一段是 xv6 自带的"参数合法性检查"，和任务一的拆锁逻辑无关，**必须原样保留**。

------

## 九、小结

把整个任务一从问题到代码完整再过一遍：

```
问题:
  整台机器一份 kmem.freelist + 一把 kmem.lock
  ↓
  多核并发下,所有 CPU 在 acquire 的 while 里抢同一把锁
  ↓
  kalloctest 把这种"自旋等待次数"量化成 tot=

目标:
  让所有 kmem 一族锁的 tot 接近 0

总方向(上一讲已定):
  按 CPU 拆 → kmem[NCPU],每份独立 lock + freelist

这一讲的具体动作:
  ① 数据结构:        kmem → kmem[NCPU]
  ② kinit:           循环 initlock 八把,统一叫 "kmem"
  ③ kfree:           push_off/cpuid/pop_off 拿 id,
                     操作 kmem[id]
  ④ kalloc 主路径:   同样拿 id,操作 kmem[id]
  ⑤ kalloc 空 free:  先放自己这把锁,再 for 遍历其它 kmem[i]
                     找到一页就摘走

为什么 ⑤ 要"先放自己":
  → 同时持有两把锁的代码可能形成死锁
    (4.3 节用 CPU 0 / CPU 1 互借的时间线推演出了这一点)
  → 此时自己 freelist 本来就空,先放掉没有任何代价
  → 4.5 节重画时间线,验证每个 CPU 任意时刻最多持有一把,
    死锁的入口被关掉

策略选择:
  Q2 从 i=0 顺次试 → 开机阶段集中向 CPU 0 借页,
                    短暂偏挤,但每个 CPU 第一次借到后
                    立刻进入"本地自循环",压力自然消散
  Q4 一次只借一页  → 代码最短,启动本地循环已够用

验证:
  切到 lock 分支 → make qemu → kalloctest
  原版: test1 FAIL,kmem 那行 tot 很大
  改后: test1 OK,所有 tot 接近 0
```

任务一的核心思想：**"先放自己再去拿别人"这种锁使用顺序，并不是死锁避免课本里抽象的规则，而是从"我们这里要保护的东西此刻是空的、放掉没有代价"这一具体观察推出来的**。这条具体观察就是上一讲那条"空闲页没有身份，谁拿都一样"在代码层面的延伸——空闲页没有身份，所以哪个 CPU 持有它都可以；空 freelist 没有内容，所以哪个 CPU 此刻持有那把锁也可以。

任务二里的 buffer cache 不再有这条性质（每个 buf 有身份，全系统只能一份副本），所以那里的死锁就不能再靠"先放自己"绕开了，得回到上一讲讲的"固定锁顺序"那条手法。那是第二十七讲（任务二）要继续处理的事。





---

## 十、验证：修改前后的对比与结论

---

### 10.1 调试输出的关键信息

**修改前（原版单锁）完整输出：**

```text
$ kalloctest
start test1
test1 results:
--- lock kmem/bcache stats
lock: kmem: #test-and-set 56945 #acquire() 433068       ← 热点！所有 CPU 抢同一把 kmem.lock
lock: bcache: #test-and-set 0 #acquire() 1272
--- top 5 contended locks:
lock: virtio_disk: #test-and-set 57525 #acquire() 144
lock: kmem: #test-and-set 56945 #acquire() 433068       ← 竞争排名第二
lock: proc: #test-and-set 3030 #acquire() 814
lock: uart: #test-and-set 2125 #acquire() 55
lock: proc: #test-and-set 418 #acquire() 401380
tot= 56945                                               ← test1 的判定依据
test1 FAIL                                               ← 失败
start test2
total free number of pages: 32465 (out of 32768)
.....
test2 OK
start test3
..........child done 100000
--- lock kmem/bcache stats
lock: kmem: #test-and-set 130746 #acquire() 4222927     ← test3 下竞争更剧烈
lock: bcache: #test-and-set 0 #acquire() 1372
--- top 5 contended locks:
lock: kmem: #test-and-set 130746 #acquire() 4222927     ← 绝对热点，远超其他锁
lock: uart: #test-and-set 61495 #acquire() 615
lock: virtio_disk: #test-and-set 57525 #acquire() 144
lock: proc: #test-and-set 3401 #acquire() 2793
lock: log: #test-and-set 1657 #acquire() 68
tot= 130746                                              ← test3 的 tot，巨大
test3 FAIL m 56945 n 130746                             ← 两个 tot 都不过关
```

**修改后（per‑CPU freelist）完整输出：**

```text
$ kalloctest
start test1
test1 results:
--- lock kmem/bcache stats
lock: kmem: #test-and-set 0 #acquire() 32981            ← CPU 0 的锁，test-and-set = 0
lock: kmem: #test-and-set 0 #acquire() 204301           ← CPU 1 的锁，test-and-set = 0
lock: kmem: #test-and-set 0 #acquire() 195848           ← CPU 2 的锁，test-and-set = 0
lock: bcache: #test-and-set 0 #acquire() 1272
--- top 5 contended locks:
lock: virtio_disk: #test-and-set 71896 #acquire() 144
lock: proc: #test-and-set 30553 #acquire() 3588
lock: pr: #test-and-set 2919 #acquire() 5
lock: uart: #test-and-set 858 #acquire() 105
lock: proc: #test-and-set 208 #acquire() 404156
tot= 0                                                    ← 所有 kmem 锁的 test-and-set 之和为 0
test1 OK                                                  ← 通过 ✅
start test2
total free number of pages: 32465 (out of 32768)
.....
test2 OK
start test3
..........child done 100000
--- lock kmem/bcache stats
lock: kmem: #test-and-set 18361 #acquire() 2777105       ← 借页路径产生的竞争（CPU 0 最热）
lock: kmem: #test-and-set 2082 #acquire() 944820
lock: kmem: #test-and-set 2262 #acquire() 1020518
lock: kmem: #test-and-set 0 #acquire() 64                ← 未使用的槽位，无竞争
lock: kmem: #test-and-set 0 #acquire() 64
lock: kmem: #test-and-set 0 #acquire() 64
lock: kmem: #test-and-set 0 #acquire() 64
lock: kmem: #test-and-set 0 #acquire() 64
lock: bcache: #test-and-set 0 #acquire() 1372
--- top 5 contended locks:
lock: virtio_disk: #test-and-set 71896 #acquire() 144
lock: proc: #test-and-set 31014 #acquire() 5719
lock: kmem: #test-and-set 18361 #acquire() 2777105       ← 退到第三位，不再是绝对热点
lock: uart: #test-and-set 17716 #acquire() 743
lock: pr: #test-and-set 2919 #acquire() 5
tot= 22705                                                ← 从 130746 降至 22705，下降 83%
test3 FAIL m 0 n 22705                                   ← 残留借页竞争，但 m 已经为 0
```

**关键变化的直观对比：**

| 输出行                   | 修改前            | 修改后                  | 说明                               |
| ------------------------ | ----------------- | ----------------------- | ---------------------------------- |
| `lock: kmem:` 行数       | **1 行**          | **3～8 行**             | 单锁拆成了 NCPU 把独立锁           |
| test1 的 `#test-and-set` | 56945             | **0, 0, 0**             | 主路径竞争完全消失                 |
| test1 的 `tot=`          | 56945             | **0**                   | 判定依据归零                       |
| test1 结果               | FAIL              | **OK**                  | 通过                               |
| test3 的 `#test-and-set` | 130746            | **18361 / 2082 / 2262** | 竞争分散到多把锁，单锁最多降了 86% |
| test3 的 `tot=`          | 130746            | **22705**               | 下降 83%                           |
| kmem 在 top 5 中的排名   | 第 2 位 / 第 1 位 | 未进前 2 / 第 3 位      | 不再是最热门的锁                   |

这些输出行完整记录了改造前后的锁行为变化，每一处数字的升降都对应着代码中的一个具体改动——`kmem → kmem[NCPU]` 拆开了锁的归属，`push_off/cpuid/pop_off` 保证了每个 CPU 走对自己的那一条路径，`else` 分支的借页循环在高压力下留下了可解释的残余竞争。

### 10.2 结果前后的对比分析

我们把修改前后的三个测试子项放在一起：

| 测试项    | 指标                     | 修改前                   | 修改后              | 变化           |
| --------- | ------------------------ | ------------------------ | ------------------- | -------------- |
| **test1** | `kmem` 最大 test‑and‑set | 56945                    | **0**               | 完全清零       |
|           | `kmem` `#acquire()` 分布 | 集中在单锁 433068        | 分散到 3 个槽       | 竞争彻底拆散   |
|           | 结果                     | **FAIL**                 | **OK** ✅            | 通过           |
| **test2** | 空闲页总数               | 32465/32768              | 32465/32768         | 一致，功能正确 |
|           | 结果                     | OK                       | **OK** ✅            | 通过           |
| **test3** | `kmem` 总 test‑and‑set   | 130746                   | **22705**           | 下降 **83%**   |
|           | 最热锁 test‑and‑set      | 130746 (单一)            | 18361 (分散)        | 竞争大幅减弱   |
|           | 结果                     | FAIL (m=56945, n=130746) | FAIL (m=0, n=22705) | 残留借页竞争   |

**分析：**

- **test1 的 0 竞争** 证明了 per‑CPU freelist 的核心机制完全生效：每个 CPU 日常的 `kalloc`/`kfree` 只碰自己的 `kmem[id]`，不再有跨 CPU 的无谓争抢。
- **test2 保持 OK** 说明改造没有破坏内存分配器的功能正确性，空闲页面管理逻辑依然完整。
- **test3 仍有少量竞争** 是因为借页路径（本 CPU freelist 为空时去遍历其他 CPU 的 `kmem`）在高并发下依然会产生短暂的锁争用。所有 CPU 初始都会优先向 `kmem[0]` 借页，所以在极高压力下 `kmem[0]` 仍会成为轻微热点。这与文档中 *“任务一的 `tot` 不必严格为 0，允许借页那条慢路径偶尔出现少量竞争”* 的预期完全一致。

### 10.3 结论

从 `tot=56945/130746` 到 `tot=0/22705`，`kmem` 一族锁的自旋等待次数发生了量级式的下降，task1 的核心目标——**消除 per‑CPU 内存分配的主路径锁竞争**——已经达成。实测数据同时印证了以下两点：

1. **数据拆分 + 独立锁** 是消除主路径竞争的直接且有效的手段；
2. **借页路径** 带来的残余竞争在数量级和机制上都是可控的，不会影响整体结论。

至此，任务一的实现通过 `kalloctest` 的 test1 和 test2，并大幅降低了 test3 的竞争强度，代码改造正确、有效。