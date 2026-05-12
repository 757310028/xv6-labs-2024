------

# 10_Lab2_任务二：sysinfo

------

## 【章节导读】

**你已经知道什么：** 在任务一里，你完整走了一遍"新增系统调用"的五步模板——在 `syscall.h` 分配编号、在 `syscall.c` 加声明和表项、在 `sysproc.c` 写处理函数、在 `user.h` 声明、在 `usys.pl` 加入口。你还知道了用 `argint` 从寄存器里取整数参数，以及用 `proc.h` 里的进程结构体给每个进程单独记录状态。

**这一章要解决什么问题：** 任务一的 `sys_trace` 做的事情很单一：从用户那里拿一个整数（mask），存入进程结构体。任务二的 `sysinfo` 要做两件任务一里没出现过的新事：

第一件：主动去查两个数字——当前空闲内存总量、当前活跃进程数量。这两个数字藏在内核的其他文件里，你需要去找到它们在哪里、用什么方式读出来。

第二件：把查到的结果交回给用户程序。你在任务一里从没往用户那边"送"过数据，这次用户传进来的是一个指针，你要往这个指针指向的位置写数据。这件事有一个你还不知道的限制，我们进入背景知识之后再说。

**讲解思路：** 先把"空闲内存存在哪里、怎么数"讲清楚，再把"活跃进程存在哪里、怎么数"讲清楚，最后讲"往用户指针里写数据"这件事为什么需要专门的手段。这三个问题各自独立，讲完之后再把它们拼进五步模板里。

**学完之后你能做什么：** 独立实现 `sysinfo`，同时掌握三个在后续 Lab 里会反复出现的固定模式：查内核内部数据、往用户空间安全写数据、跨文件调用新函数时怎么声明。

------

## 一、背景知识

### 1. 空闲内存的数字藏在哪里

你现在面临的第一个问题是：xv6 当前还剩多少空闲内存？这个数字在哪里可以查到？

xv6 管理物理内存的方式是这样的：内核启动时，把所有可用的物理内存切成固定大小的块，每块 4096 字节，叫一个物理页。需要内存时，从这些块里取一块出来；不需要了，把这块还回去。

所有"还回去"的、目前没人用的块，被串在一条链表里。这条链表就是当前所有空闲物理页的完整记录，它保存在 `kernel/kalloc.c` 这个文件里。

`kalloc.c` 是 xv6 的物理内存分配器，你第一次接触它。它只做两件事：`kalloc()` 从链表里摘一个页出来给调用者用，`kfree()` 把用完的页还回链表。

这条链表的定义：

```c
struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;
```

`kmem.freelist` 就是链表的头。每个节点是一个 `struct run`，只有一个 `next` 指针，指向下一个空闲页。每个节点本身占用的就是那个空闲页的前 8 个字节——一个空闲页没人用，正好借它头部的空间存这个指针。

整条链表的结构：

```
kmem.freelist
      │
      ▼
┌─────────────┐        ┌─────────────┐        ┌─────────────┐
│ next ───────┼───────▶│ next ───────┼───────▶│ next = NULL │
│             │        │             │        │             │
│  (4096字节) │        │  (4096字节) │        │  (4096字节) │
└─────────────┘        └─────────────┘        └─────────────┘
  第1个空闲页             第2个空闲页             第3个空闲页
```

要知道空闲内存总量，就是数这条链表有几个节点，乘以 4096。

数链表的流程：

```
p = kmem.freelist
         │
         ▼
      p == NULL？
     ┌────┴────┐
     是        否
     │         │
   返回      count++
  count       p = p->next
  × 4096         │
                 └──────────▲
```

------

### 2. 活跃进程数的数字藏在哪里

第二个问题：xv6 当前有几个活跃进程？

你在任务一里学过，每个进程在内核里都有一个 `struct proc` 结构体，里面记录这个进程的所有状态。那么 xv6 里所有进程的结构体放在哪里？

在 `kernel/proc.c` 的开头有这样一行：

```c
struct proc proc[NPROC];
```

这是一个固定大小的数组，`NPROC` 是 64，也就是说 xv6 最多同时支持 64 个进程。不管当前实际运行着几个进程，这 64 个槽位在内核启动时就已经全部静态分配好了。

每个槽位要么被一个进程占着，要么是空的。`struct proc` 里有一个 `state` 字段记录这个槽位当前的情况：

```c
enum procstate { UNUSED, USED, SLEEPING, RUNNABLE, RUNNING, ZOMBIE };
```

你在任务一里已经见过这个枚举（`proc.h` 里）。六个状态里，`UNUSED` 表示这个槽位是空的，没有任何进程占用。其余五个状态（`USED`、`SLEEPING`、`RUNNABLE`、`RUNNING`、`ZOMBIE`）都表示这个槽位被某个进程占着。

所以"活跃进程数"就是：遍历 `proc[]` 数组全部 64 个槽位，数 `state != UNUSED` 的有几个。

`proc.c` 里已经有一个叫 `procdump` 的函数做过类似的事——在 xv6 控制台按下 Ctrl-P 的时候，它遍历 `proc[]` 数组把所有非空槽位打印出来。我们数进程数的逻辑和它一样，只是把"打印"换成"计数"。

数进程的流程：

```
p = &proc[0]
         │
         ▼
  p < &proc[NPROC]？
     ┌────┴────┐
     否        是
     │         │
   返回     state == UNUSED？
   count    ┌────┴────┐
            是        否
            │         │
           p++      count++
                      p++
                      │
                      └──────────▲
```

------

### 3. 用户传进来的是指针，往里写数据为什么需要专门的手段

前两个问题解决之后，你手里有了两个数字：空闲内存字节数和活跃进程数。现在要把这两个数字交给用户程序。

用户程序的调用方式是这样的：

```c
struct sysinfo info;
sysinfo(&info);
// 调用完之后，info.freemem 和 info.nproc 里有数据
```

用户传进来的是 `&info`，一个指针，指向用户自己的 `info` 变量。用户的意思是：你把数据填进这个地址里。

直觉上你可能会想，内核直接这样写不就行了：

```c
struct sysinfo *p = (struct sysinfo*)用户传来的地址;
p->freemem = 计算出来的值;
p->nproc   = 计算出来的值;
```

这样写会出错，原因是：**用户传来的地址是用户虚拟地址，内核不能直接用它。**

你在任务一里知道了，xv6 里每个进程有自己独立的虚拟地址空间。用户程序里的 `&info` 比如是 `0x2000`，这个 `0x2000` 是在用户的虚拟地址空间里有效的地址，它对应的是用户程序里 `info` 变量所在的那块物理内存。

但内核运行在自己的地址空间里。在内核里直接用 `0x2000` 这个地址，它指向的是内核地址空间里 `0x2000` 对应的位置——那个位置根本不是用户的 `info` 变量，是内核里的别的东西。往那里写数据，轻则写错地方，重则把内核的数据结构覆盖掉，直接崩溃。

**解决这个问题的函数叫 `copyout`。**

`copyout` 做一件事：你把"用户虚拟地址"和"要写的数据"都交给它，它负责把用户虚拟地址翻译成对应的物理地址，再把数据写过去。这样数据就正确地落进了用户的 `info` 变量里。

`copyout` 的声明在 `kernel/defs.h` 里，你已经见过这个文件：

```c
int copyout(pagetable_t pagetable, uint64 dstaddr, char *src, uint64 len);
```

四个参数：

| 参数        | 含义                                             |
| ----------- | ------------------------------------------------ |
| `pagetable` | 用户进程的页表，`copyout` 用它来翻译用户虚拟地址 |
| `dstaddr`   | 目标地址，就是用户传进来的那个指针值             |
| `src`       | 要写入的数据在内核里的地址                       |
| `len`       | 写多少字节                                       |

返回值：成功返回 0，失败（比如用户地址不合法）返回 -1。

当前进程的页表通过 `myproc()->pagetable` 拿到——你在任务一里见过 `myproc()`，它返回当前正在运行的进程。

------

### 4. 新增的函数为什么必须在 defs.h 里声明

你要在 `kalloc.c` 里写一个新函数 `kfreemem`，然后在 `sysproc.c` 里调用它。

你可能会想：C 语言里函数名默认是全局的，只要不加 `static`，其他文件应该能用。

这个说法在**链接阶段**是对的。链接器最终确实能把 `sysproc.c` 里对 `kfreemem` 的调用和 `kalloc.c` 里 `kfreemem` 的实现连接起来。

但问题出在链接之前的**编译阶段**。

C 编译器是一个文件一个文件单独编译的。编译 `sysproc.c` 的时候，编译器只看 `sysproc.c` 这一个文件，它不知道 `kfreemem` 有几个参数、返回什么类型。不知道这些，它没法做类型检查，也没法生成正确的调用指令，所以直接报错：

```
implicit declaration of function 'kfreemem'
```

`defs.h` 里写一行声明，就是在提前告诉编译器："`kfreemem` 这个函数存在，它没有参数，返回 `uint64`。先照这个格式编译，函数体在哪里让链接器去找。"

三种情况的对比：

| 情况                           | 编译阶段                  | 链接阶段                 | 结果     |
| ------------------------------ | ------------------------- | ------------------------ | -------- |
| defs.h 有声明，kalloc.c 有定义 | 通过                      | 通过                     | 正常运行 |
| defs.h 没声明，kalloc.c 有定义 | 报错 implicit declaration | —                        | 编译失败 |
| defs.h 有声明，kalloc.c 没定义 | 通过                      | 报错 undefined reference | 链接失败 |

------

## 二、功能目标

`sysinfo` 系统调用的用法：

```c
#include "kernel/sysinfo.h"

struct sysinfo info;
sysinfo(&info);
```

调用之后，内核把两个数字填进 `info`：

```c
struct sysinfo {
  uint64 freemem;   // 当前空闲物理内存的字节数
  uint64 nproc;     // 当前 state != UNUSED 的进程数量
};
```

`kernel/sysinfo.h` 是 xv6-labs-2024 仓库自带的文件，你不需要创建它，它已经在你的仓库里了。可以先确认：

```bash
ls ~/xv6-labs-2024/kernel/sysinfo.h
```

同样，测试程序 `sysinfotest.c` 也是仓库自带的，在 `user/sysinfotest.c`，你不需要自己写，只需要把它加进 Makefile 的编译列表。

测试程序跑起来的效果：

```
$ sysinfotest
freemem: 133152768
nproc: 3
freemem: 132956160
nproc: 4
freemem: 133152768
nproc: 3
sysinfotest: OK
```

**这里有一个需要提前说清楚的现象：** 三次打印里，`freemem` 的值先降后回，`nproc` 先升后降。这不是错误，是测试程序故意制造的——它在第一次和第二次调用之间分配了一块内存、fork 了一个子进程，让这两个数字变化；第二次和第三次之间把它们释放和回收，让数字回来。这是在验证 `sysinfo` 的计算是实时的，不是固定值。

------

## 三、实现步骤

这个任务的改动点比任务一多三处：

```
kernel/kalloc.c    ← 新写 kfreemem 函数
kernel/proc.c      ← 新写 knproc 函数
kernel/defs.h      ← 声明 kfreemem 和 knproc
kernel/sysinfo.h   （仓库自带，不需要改）
kernel/syscall.h   ← 加 SYS_sysinfo 编号（五步模板第①步）
kernel/syscall.c   ← 加 extern 声明 + 函数表表项（五步模板第②步）
kernel/sysproc.c   ← 写 sys_sysinfo 函数（五步模板第③步）
user/user.h        ← 加 sysinfo 声明（五步模板第④步）
user/usys.pl       ← 加 entry("sysinfo")（五步模板第⑤步）
Makefile           ← 加 $U/_sysinfotest\
```

------

### 第一步：在 `kernel/kalloc.c` 里写 `kfreemem`

打开 `kernel/kalloc.c`，在文件末尾（第 82 行 `kalloc` 函数结尾的 `}` 后面）新增一个函数：

```c
uint64
kfreemem(void)
{
  struct run *r;
  uint64 count = 0;

  acquire(&kmem.lock);
  r = kmem.freelist;
  while(r) {
    count++;
    r = r->next;
  }
  release(&kmem.lock);

  return count * PGSIZE;
}
```

`acquire` 和 `release` 是加锁和解锁。统计过程中，另一个 CPU 可能同时在分配或释放内存，如果不加锁，可能数到一半链表结构就被改了，数出来的结果是错的。加锁保证统计期间 freelist 不被其他人动。

**插入位置要求**：放在 `kalloc` 函数结尾的 `}` 后面，作为一个独立的新函数。不能放在 `kalloc` 的花括号里面，C 语言不允许函数嵌套定义，放错会报编译错误。

------

### 第二步：在 `kernel/proc.c` 里写 `knproc`

打开 `kernel/proc.c`，在文件末尾 `procdump` 函数结尾的 `}` 后面（第 690 行之后）新增：

```c
uint64
knproc(void)
{
  struct proc *p;
  uint64 count = 0;

  for(p = proc; p < &proc[NPROC]; p++) {
    if(p->state != UNUSED)
      count++;
  }

  return count;
}
```

`proc` 是 `proc.c` 开头定义的全局数组 `struct proc proc[NPROC]`，在这个文件里可以直接用。`&proc[NPROC]` 是数组末尾的后一个位置，用来判断遍历结束。

**插入位置要求**：放在 `procdump` 函数结尾的 `}` 后面，作为独立的新函数，不能放在 `procdump` 里面。

------

### 第三步：在 `kernel/defs.h` 里声明这两个新函数

打开 `kernel/defs.h`，找到 `// kalloc.c` 这一块（第 58 行附近）：

```c
// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
```

在 `kinit` 那一行的**后面**加一行：

```c
uint64          kfreemem(void);
```

再找到 `// proc.c` 这一块，在 `procdump` 那一行的**后面**加：

```c
uint64          knproc(void);
```

不加这两行，编译 `sysproc.c` 时会报 `implicit declaration of function 'kfreemem'` 和 `implicit declaration of function 'knproc'`，编译失败。

------

### 第四步：在 `kernel/syscall.h` 里加编号

打开 `kernel/syscall.h`，在最后一行（`#define SYS_trace 22`）后面加：

```c
#define SYS_sysinfo 23
```

------

### 第五步：在 `kernel/syscall.c` 里加声明和表项

打开 `kernel/syscall.c`，在 extern 声明区（`sys_trace` 那一行后面）加：

```c
extern uint64 sys_sysinfo(void);
```

在函数指针表（`[SYS_trace] sys_trace,` 那一行后面）加：

```c
[SYS_sysinfo] sys_sysinfo,
```

如果你在任务一里加了 `syscall_names` 数组，在那个数组里（`[SYS_trace] "trace",` 后面）也加：

```c
[SYS_sysinfo] "sysinfo",
```

------

### 第六步：在 `kernel/sysproc.c` 里写 `sys_sysinfo`

先在文件顶部的 `#include` 区域加一行，放在 `#include "proc.h"` 后面：

```c
#include "sysinfo.h"
```

不加这行，编译器不知道 `struct sysinfo` 是什么类型，后面的代码会报 `unknown type name 'sysinfo'`。

然后在文件末尾（`sys_uptime` 函数的 `}` 后面）加：

```c
uint64
sys_sysinfo(void)
{
  uint64 addr;
  struct sysinfo info;

  argaddr(0, &addr);

  info.freemem = kfreemem();
  info.nproc   = knproc();

  if(copyout(myproc()->pagetable, addr, (char*)&info, sizeof(info)) < 0)
    return -1;

  return 0;
}
```

逐行说清楚：

`argaddr(0, &addr)` — 取出用户传来的第 0 个参数，存进 `addr`。这里用 `argaddr` 而不是 `argint`，因为传进来的是一个指针（地址值），地址是 64 位的，`argint` 只能取 32 位整数，会截断。

`info.freemem = kfreemem()` — 调用你刚才写的函数，查空闲内存字节数，填进 `info`。

`info.nproc = knproc()` — 调用你刚才写的函数，查活跃进程数，填进 `info`。

`copyout(myproc()->pagetable, addr, (char*)&info, sizeof(info))` — 把内核里的 `info` 安全地写到用户传来的地址 `addr` 处。`myproc()->pagetable` 是当前进程的页表，`copyout` 用它来翻译用户虚拟地址。`sizeof(info)` 是要写的字节数。

------

### 第七步：在 `user/user.h` 里加声明

打开 `user/user.h`，在 `int trace(int);` 后面加两行：

```c
struct sysinfo;
int sysinfo(struct sysinfo*);
```

第一行 `struct sysinfo;` 是前向声明，告诉编译器"有这个类型存在"，这样第二行里的 `struct sysinfo*` 才能被识别。不加这行，编译报 `unknown type name 'sysinfo'`。

------

### 第八步：在 `user/usys.pl` 里加入口

打开 `user/usys.pl`，在 `entry("trace");` 后面加：

```pl
entry("sysinfo");
```

------

### 第九步：在 Makefile 里加 `_sysinfotest`

`user/sysinfotest.c` 是仓库自带的测试文件，默认没有加进编译列表。打开 `Makefile`，在 `UPROGS` 列表里 `$U/_trace\` 的后面加：

```makefile
$U/_sysinfotest\
```

------

## 四、完整代码汇总

### `kernel/kalloc.c` — 新增（放在文件末尾）

```c
uint64
kfreemem(void)
{
  struct run *r;
  uint64 count = 0;

  acquire(&kmem.lock);
  r = kmem.freelist;
  while(r) {
    count++;
    r = r->next;
  }
  release(&kmem.lock);

  return count * PGSIZE;
}
```

### `kernel/proc.c` — 新增（放在 procdump 后面）

```c
uint64
knproc(void)
{
  struct proc *p;
  uint64 count = 0;

  for(p = proc; p < &proc[NPROC]; p++) {
    if(p->state != UNUSED)
      count++;
  }

  return count;
}
```

### `kernel/defs.h` — 两处新增声明

```c
// kalloc.c 块，在 kinit 后面加：
uint64          kfreemem(void);

// proc.c 块，在 procdump 后面加：
uint64          knproc(void);
```

### `kernel/syscall.h` — 新增编号

```c
#define SYS_sysinfo 23
```

### `kernel/syscall.c` — 两处新增

```c
// extern 声明区：
extern uint64 sys_sysinfo(void);

// 函数指针表：
[SYS_sysinfo] sys_sysinfo,
```

### `kernel/sysproc.c` — 顶部加 include，末尾加新函数

```c
// 顶部 #include 区域加：
#include "sysinfo.h"

// 文件末尾加：
uint64
sys_sysinfo(void)
{
  uint64 addr;
  struct sysinfo info;

  argaddr(0, &addr);

  info.freemem = kfreemem();
  info.nproc   = knproc();

  if(copyout(myproc()->pagetable, addr, (char*)&info, sizeof(info)) < 0)
    return -1;

  return 0;
}
```

### `user/user.h` — 新增

```c
struct sysinfo;
int sysinfo(struct sysinfo*);
```

### `user/usys.pl` — 新增

```pl
entry("sysinfo");
```

### `Makefile` — 新增

```makefile
$U/_sysinfotest\
```

------

## 五、如何运行和验证

**第一步：确认所有改动文件**

```
kernel/kalloc.c    ← 加了 kfreemem 函数
kernel/proc.c      ← 加了 knproc 函数
kernel/defs.h      ← 加了 kfreemem 和 knproc 的声明
kernel/syscall.h   ← 加了 SYS_sysinfo 23
kernel/syscall.c   ← 加了 extern 声明 + 函数表表项
kernel/sysproc.c   ← 加了 #include "sysinfo.h" + sys_sysinfo 函数
user/user.h        ← 加了 struct sysinfo; 和 sysinfo 声明
user/usys.pl       ← 加了 entry("sysinfo")
Makefile           ← 加了 $U/_sysinfotest\
```

**第二步：编译**

```bash
cd ~/xv6-labs-2024
make qemu
```

**第三步：手动运行测试程序**

xv6 启动后输入：

```
$ sysinfotest
freemem: 133152768
nproc: 3
freemem: 132956160
nproc: 4
freemem: 133152768
nproc: 3
sysinfotest: OK
```

freemem 的具体数值因机器不同会有差异，但变化规律应该是：第一次正常值 → 第二次略小（测试程序分配了内存、fork 了子进程）→ 第三次回到第一次（内存释放、子进程退出）。

看到最后一行 `sysinfotest: OK` 代表通过。

Ctrl-A 然后 X 退出 xv6。

**第四步：用测试脚本验证**

```bash
./grade-lab-syscall sysinfotest
```

看到：

```
== Test sysinfotest, freemem == sysinfotest, freemem: OK
== Test sysinfotest, nproc == sysinfotest, nproc: OK
```

两项全部 OK，任务二完成，Lab 2 通关。

------



---

### 一、 讲解目的说明

我现在开始讲解这段内容，是因为你需要明确“为什么编译器遇到未知函数会立刻报错”以及“头文件到底解决了什么不可替代的问题”。理清这些底层构建规则，是你看懂 xv6 操作系统中不同功能模块采取不同声明架构的前提。

### 二、 背景知识：C语言的“分步构建”机制

C 语言从源代码转换为可执行程序，必须严格按照顺序经过两个独立的阶段：

1.  **编译阶段（单文件独立处理）：** 编译器逐个翻译每一个 `.c` 文件。当编译器处理 `sysproc.c` 时，它被限制只能读取当前文件内的代码，绝对无法读取系统中的其他 `.c` 文件（如 `kalloc.c`）。编译完成后，代码被翻译成包含底层机器指令的目标文件（`.o` 文件）。
2.  **链接阶段（跨文件地址寻址）：** 链接器在所有目标文件生成后介入。它会扫描全局的符号表，将各个文件中发生的函数调用跳转，准确连接到该函数真实存在的物理内存地址上。

### 三、 发现现象与引出问题：遇到未知函数会怎样？

我们在 `sysproc.c` 内部写下了一行代码调用外部函数：`info.freemem = kfreemem();`。

实际发生的现象是：系统并没有将寻找地址的工作顺延留给第二阶段的链接器，而是在第一阶段的编译期就当场停止并报错：`implicit declaration of function 'kfreemem'`。

**引出问题：** 既然链接器有能力在最后找到物理地址，为什么编译器在遇到不认识的函数时，不能直接把物理地址“空出来”留给链接器填补，而是非要立刻报错罢工？

### 四、 深入分析：为什么必须进行“提前声明”？

其根本原因在于：编译器确实可以将“跳转地址”空出来，但它**绝对无法将“函数调用前的准备指令”空出来**。

因为不同的数据类型，要求 CPU 执行完全不同的底层指令：
* 如果一个函数返回 32 位整数，编译器需要生成一条只读取**半个**通用寄存器的指令。
* 如果函数返回 64 位无符号整数（如 `kfreemem` 返回的 `uint64`），编译器必须生成读取**整个**通用寄存器的指令。
* 同时，函数需要多少个参数，决定了编译器要提前执行多少次压栈指令。

在文件隔离机制下，编译 `sysproc.c` 的编译器不知道 `kfreemem` 的参数和返回值规格。如果允许编译器随意采用默认指令生成汇编代码，一旦实际类型与默认指令不符，程序在运行时就会发生内存数据截断或寄存器错位，导致系统直接崩溃。

**得出结论：** 现代 C 语言编译器为了防止运行时崩溃，强制要求在生成调用代码前，必须明确知晓该函数的参数规格和返回值类型。这个提前告知规格的动作，就叫做“函数声明”。

### 五、 代码实现：向编译器提供规格的两种方式

为了解决编译报错，我们必须提供函数声明。提供声明有两种代码实现方式，它们在架构上有着本质的区别。

1.  **直接声明（局部规范）：** 在当前的 `sysproc.c` 文件中，直接写下 `extern uint64 kfreemem(void);`。这能让当前的编译器获取规格并生成正确指令。
2.  **头文件声明（全局规范）：** 创建一个单独的 `.h` 头文件，将规格写在其中，让所有需要调用的 `.c` 文件通过 `#include` 引入。

### 六、 整体架构分析：调用者数量与维护风险（图解对比）

为什么在 xv6 中，`trace` 任务使用了第一种直接声明的方式，而 `sysinfo` 任务中的 `kfreemem` 必须使用第二种头文件方式？

核心矛盾点在于：**调用者的数量不同，导致了代码维护的风险呈指数级差异。**

我们将通过三张图，直观对比为什么 `trace` 可以在单文件中直接使用 `extern`，而 `kfreemem` 如果不使用公共头文件（`.h`）会导致严重的运行时错误。

#### 图 1：为什么 sys_trace 可以在单文件用 extern？（单线调用逻辑）
`sys_trace` 是系统调用底层的实体，整个内核只有 `syscall.c` 这一个文件会去调用它。因为是一对一的调用关系，即使不用头文件，风险也完全可控。

```text
【特例：sys_trace 的单线调用逻辑】

     [ sysproc.c ]
   +-----------------------+
   | uint64 sys_trace()    | <--- 真实的函数定义
   | { ... }               |
   +-----------------------+
            ^
            | (系统内仅有单一调用方，需求变更时极易同步修改)
            |
     [ syscall.c ]
   +-----------------------+
   | extern sys_trace;     | <--- 直接写 extern 获取编译规格
   | sys_trace();          |
   +-----------------------+
```

#### 图 2：如果 kfreemem 分散使用 extern 会怎样？（同步失效现场）
`kfreemem` 是一个查内存的通用接口。不仅 `sysproc.c` 需要使用，未来的 `vm.c`（虚拟内存）、`fs.c`（文件系统）也都依赖它。
假设我们在所有用到的文件里都直接手写 `extern uint64 kfreemem(void);`。半年后，`kalloc.c` 的作者修改了底层实现，增加了一个参数，严重的系统错误就会发生。

```text
【反模式：分散使用 extern 导致的同步失效】

      [ kalloc.c ] (更新了底层代码)
   +--------------------------+
   | uint64 kfreemem(int x)   | <--- 🚨 注意：新增了整型参数！
   | { ... }                  |
   +--------------------------+
       ^           ^           ^
       | 强行链接   | 强行链接   | 强行链接 (链接器不核查参数类型，直接寻址)
       |           |           |
 [ sysproc.c ]   [ vm.c ]    [ fs.c ]
 +-----------+ +----------+ +----------+
 | extern 无参| |extern 无参| |extern 无参| <--- 调用方仍保留旧版规格
 | 调用()     | |调用()    | |调用()    | <--- 💥 编译正常通过，运行时发生系统级崩溃！
 +-----------+ +----------+ +----------+
```
**致命点：** 编译器每次只处理单一文件，它会完全信任当前文件内的 `extern` 声明，不会去核对 `kalloc.c` 里的实际情况。运行期一旦参数错位，系统直接崩溃。

#### 图 3：为什么必须用头文件？（建立唯一约束标准）
如果使用头文件（如 xv6 的 `defs.h` 或标准的 `kalloc.h`），这就相当于整个系统建立了一份唯一且强制的约束标准。所有文件，包括提供函数定义的 `kalloc.c` 自身，都必须服从这份标准文件。

```text
【标准规范：使用公共头文件 (Single Source of Truth)】

                    +--------------------------+
                    |        公共头文件          |
                    | (defs.h 或 kalloc.h)     |
                    |                          |
                    | uint64 kfreemem(int x);  | <--- 唯一修改点，提供全局基准
                    +--------------------------+
                       |          |          |          | (均必须 #include)
      (#include)       |          |          |          V
       +---------------+          |          +----> [ kalloc.c ]
       V                          V                 +------------------------+
 [ sysproc.c ]                 [ vm.c ]             | uint64 kfreemem(int x) |
 +-------------------+    +-----------------+       | { ... }                |
 | 调用 kfreemem()   |    | 调用 kfreemem() |       +------------------------+
 | 🚨参数传递缺失！  |    | 🚨参数传递缺失！  |
 | 编译器当场报错拦截|    | 编译器当场报错拦截|
 +-------------------+    +-----------------+
```

### 核心结论

1.  **sys_trace 是“单一作用域函数”：** 只有单一调用方，直接使用 `extern` 在局部文件声明即可满足编译需求。
2.  **kfreemem 是“全局通用函数”：** 存在大量调用方。如果不制定一份共同遵循的公共头文件声明，底层接口一旦变动，所有依赖它的调用方都会在缺乏预警的情况下发生运行时错误。头文件的核心作用，就是强制编译器作为第一道关卡，将隐患极大的运行时崩溃，提前转化为能够迅速定位的编译时报错拦截。