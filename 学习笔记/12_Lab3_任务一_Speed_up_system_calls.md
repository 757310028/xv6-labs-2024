# Lab 3 任务一：Speed up system calls

------

## 章节导读

**你已经知道的：**

在 Lab 2 里，你亲手走过了一次完整的系统调用路径：用户程序执行 `ecall` 指令，控制权经由 trampoline 页跳入内核，内核执行完 `sys_getpid` 之类的函数之后，再经由 `usertrapret` 和 trampoline 跳回用户空间。

```
trampoline
= tramp + line（历史词源不用管）
实际含义：蹦床 / 跳板
→ 用来“跳过去再跳回来”
（用户态 ↔ 内核态 的跳板）

usertrapret
= user + trap + ret
user = 用户态
trap = 陷入内核（中断/系统调用）
ret  = return（返回）
→ 含义：从“trap处理完”返回用户态

userret（在 trampoline 里）
= user + ret
→ 含义：返回用户态（真正执行 sret 的地方）
```



你还知道，用户程序和内核使用各自独立的页表。同一个虚拟地址在两套页表下翻译出来的物理地址不同，所以内核不能直接读写用户指针，必须用 `copyout`/`copyin` 来搬运数据。

但你也看到了一个例外：`TRAMPOLINE` 这一页被同时映射进了用户页表和内核页表，并且映射到同一块物理内存。这让 CPU 在切换地址空间的瞬间，仍然能继续执行 trampoline 里的代码。

```
正常情况：
用户页表 ≠ 内核页表
→ 一旦切换页表，当前代码可能“断掉”

但这里有个例外：
TRAMPOLINE 这一页：同时存在于
✔ 用户页表
✔ 内核页表
而且指向同一块物理内存

结果：
切页表前在执行这页代码
切页表后还是这页代码
→ CPU 不会“断执行”

一句话：
TRAMPOLINE = 一页“无论怎么切页表都能继续跑”的跳板代码
```



你现在已经知道：**同一块物理页可以同时出现在两套不同的页表里，各自用不同的虚拟地址访问它。**

**你还不知道的：**

这个"两张页表共享同一块物理页"的机制，除了用在 trampoline 上，还能用来做什么。

**这一章要解决的问题：**

`getpid()` 是一个极其频繁被调用的系统调用。但它做的事情非常简单：直接返回 `myproc()->pid`，只读一个整数。然而哪怕只读这一个整数，也必须走完完整的系统调用路径。

这一讲要讲的是：利用"两张页表可以共享同一块物理页"这个已经知道的机制，让用户程序在完全不进入内核的情况下，直接读到自己的 PID。

**讲解思路：**

先把"一次系统调用到底要付出什么代价"讲清楚，再说明为什么 `getpid` 这个特定场景完全可以绕过这条路径。然后逐步讲清楚 USYSCALL 机制的设计，最后走完所有需要修改的代码。

**学完之后你能做到的：**

理解为什么共享物理页可以替代系统调用，能独立完成 USYSCALL 页的分配、映射、释放，以及在进程启动时把 PID 填进去。

------

## 一、背景知识：一次系统调用的代价

### 1.1 先看 getpid 做了什么

你在 `sysproc.c` 里已经见过 `sys_getpid` 的实现：

```c
uint64
sys_getpid(void)
{
  return myproc()->pid;
}
```

它做的事情只有一步：通过 `myproc()` 找到当前进程结构体，然后读出 `pid` 字段。

这件事极其简单。pid 从进程创建时就被写入 `struct proc`，此后不再改变。

**问题就在这里：** 如果我们要读的只是这样一个"从不改变"的整数，为什么还要走系统调用？

------

### 1.2 一次系统调用实际要经历什么

先从你已经知道的出发：用户程序执行 `ecall`，CPU 要进入内核去处理系统调用。

这里自然会产生第一个问题：**用户程序正在用“用户页表”，内核代码在“内核页表”里，那 CPU 是怎么安全地“跳进去”的？**

如果直接切页表，会有一个风险：
👉 当前正在执行的代码，切页表之后可能“找不到了”，CPU 就没法继续执行。

这就是为什么需要一段**在两边都能访问的代码**。

于是引出第一个关键东西：

```text
trampoline = 一页同时映射在用户页表 + 内核页表的代码页
作用：保证“切页表时 CPU 还能继续执行”
```

------

接下来问题变成：
👉 CPU 进入内核时，第一条执行的代码应该干什么？

答案是：**先把用户现场保存下来**，否则等会就回不去了。

这段“刚进入内核时执行的第一段代码”就是：

```text
uservec = 用户态陷入后的入口代码（在 trampoline 里）
作用：保存寄存器 + 做准备工作
```

------

那保存到哪里？
你已经知道要“保存现场”，自然会问：

👉 保存到哪块内存？

于是引出：

```text
trapframe = 一块专门用来保存用户寄存器的内存
作用：存 32 个寄存器的值
```

到这里逻辑是：

```text
uservec → 把寄存器存到 trapframe
```

------

但现在又出现新问题：

👉 现在还是在“用户页表”下运行，内核代码和数据还访问不到，怎么办？

答案是：**必须切换到内核页表**

这里涉及两个关键点：

```text
satp
= 控制“当前使用哪张页表”的寄存器

sfence.vma
= 刷新 TLB（让页表切换立刻生效）
```

所以这一阶段在做：

```text
写 satp（切到内核页表）
→ 执行 sfence.vma（刷新缓存）
```

------

现在 CPU 已经在：

✔ 内核态（supervisor）
✔ 内核页表

这时就可以进入真正的 C 代码处理逻辑了。

于是引出：

```text
usertrap
= 内核里的 C 函数
作用：处理这次 trap（比如系统调用）
```

------

处理完之后，又会产生一个对称的问题：

👉 怎么“安全地回到用户态”？

这个过程其实是刚才的**反过来**：

1. 切回用户页表（改 satp + sfence.vma）
2. 恢复寄存器（从 trapframe 读）
3. 执行返回指令

这个“准备返回”的函数是：

```text
usertrapret
= 做“回用户态前的准备”
```

真正执行最后一步的是 trampoline 里的：

```text
userret
= 恢复寄存器 + 执行 sret（回用户态）
```

------



```text
为什么需要 trampoline？
→ 因为切页表时代码不能消失

为什么需要 uservec？
→ 因为一进内核要先保存现场

为什么需要 trapframe？
→ 因为寄存器必须有地方存

为什么要 satp + sfence.vma？
→ 因为必须切页表且立即生效

为什么需要 usertrap？
→ 因为要用 C 代码处理系统调用

为什么需要 userret？
→ 因为要恢复现场并回用户态
```



```
用户程序执行 ecall 指令
       ↓
【特权级切换①：用户态 → 内核态（S-mode）】
CPU 切换到 supervisor 模式
       ↓
跳转到 trampoline 中的 uservec
       ↓
【保存寄存器：保存 32 个用户寄存器到 trapframe】
       ↓
【页表切换①：切换到内核页表 + sfence.vma 刷 TLB】
（通过修改 satp 完成）
       ↓
跳到 usertrap()
       ↓
判断是系统调用（scause == 8）
       ↓
【函数调用链开始】
usertrap()
  → syscall()
      → sys_getpid()
          → myproc()
       ↓
【函数调用链结束】
       ↓
usertrapret() 准备返回用户空间
       ↓
【页表切换②：切回用户页表 + sfence.vma 刷 TLB】
（再次修改 satp）
       ↓
【恢复寄存器：恢复 32 个用户寄存器】
       ↓
【特权级切换②：内核态 → 用户态（sret）】
执行 sret 跳回用户空间
```

整条路径里：

- 发生了两次特权级切换（用户→内核，内核→用户）
- 发生了两次页表切换（用 `sfence.vma` 刷新 TLB）
- 保存和恢复了 32 个寄存器
- 经过了多次函数调用

这些步骤每一步单独看都很快，但加在一起就比一次普通函数调用昂贵得多。

现在回头看 `sys_getpid` 实际做的事：读一个整数。

**这就是矛盾所在：**

```
为了读一个从不改变的整数
付出了两次特权级切换 + 两次页表切换 + 保存恢复 32 个寄存器的代价
```

如果一个程序在紧密循环里每次迭代都调用 `getpid()`，这个代价会被放大很多倍。

------

### 1.3 要解决这个问题，需要满足什么条件

问题已经清楚了：`sys_getpid` 需要的数据（`p->pid`）是一个写一次、读多次、从不改变的整数。

如果能让用户程序**在用户空间直接读到这个整数**，就完全不需要进内核。

但现在有一个限制：`p->pid` 存在内核的 `struct proc` 里，那是内核地址空间的数据，用户程序根本无法直接访问。

所以真正需要解决的问题是：

> **怎样让用户程序能在不进入内核的情况下，直接读到一个内核写入的值？**

从你已经知道的知识里可以推导出答案。

你知道 TRAMPOLINE 页被同时映射进了两套页表，并且指向同一块物理内存。

这说明：**只要一块物理内存同时出现在用户页表和内核页表里，内核写入的数据用户就能直接读到。**

剩下的问题就变成了：

- 分配一块物理页
- 内核把 `pid` 写进去
- 在用户页表里建立一个到这块物理页的映射
- 把权限设为"用户可读、不可写"
- 用户程序从一个固定的虚拟地址直接读出 `pid`

这就是任务一要实现的 **USYSCALL** 机制。

------

## 二、功能目标：USYSCALL 页

### 2.1 用户程序能做到什么

任务一完成之后，用户程序可以用下面这种方式读 PID，完全不走系统调用：

```c
#include "memlayout.h"

// 直接读 USYSCALL 页里的 pid
struct usyscall *u = (struct usyscall *) USYSCALL;
int pid = u->pid;
```

用户程序把 `USYSCALL` 当成一个普通的虚拟地址，直接读里面的内容，就像访问自己的栈变量一样。整个过程没有 `ecall`，没有特权级切换，没有页表切换。

------

### 2.2 这个机制涉及哪些参与者

```
内核 (struct proc)
  ↓  分配一块物理页
  ↓  把 pid 写进去
  ↓  在用户页表里建立映射

用户程序
  → 直接从固定虚拟地址 USYSCALL 读 pid
  → 不进入内核
```

其中有三个关键点要记住：

- 物理页由内核分配，内核负责填写数据
- 用户页表里这个映射的权限是**只读**（`PTE_R | PTE_U`），用户只能读，不能写
- 这块物理页**不**出现在内核页表里，内核通过内核虚拟地址（`p->usyscall` 指针）直接访问它

------

### 2.3 USYSCALL 在虚拟地址空间里放在哪

在用户虚拟地址空间的最高处，人为预留几页特殊用途的内存。

一个进程的虚拟地址空间大致是这样：低地址有代码段、数据段、堆，中间一大块空闲，然后是向下增长的栈，最后到最高地址MAXVA。最高处的几页是系统保留区，不能随便用。

```
低地址
│
├─ 代码段
├─ 数据段
├─ 堆
│
│        （中间一大块）
│
├─ 栈（向下长）
│
│
│
└─────────────── 最高地址（MAXVA）
```

xv6在最高处固定放了两页：
- TRAMPOLINE位于最顶一页，是一段跳板代码，用于用户态和内核态切换。

- TRAPFRAME在它下面一页，用来保存用户态的32个寄存器

- ```
  最高地址
  │
  ├─ TRAMPOLINE   ← 最顶一页（固定）
  ├─ TRAPFRAME    ← 往下一页
  │
  （下面才是用户空间）
  ```

Lab3要做的事情是在这两页下面再加一页，叫USYSCALL。于是布局变成：最顶是TRAMPOLINE，下面是TRAPFRAME，再下面是USYSCALL，再往下才是正常的用户空间。

```
高地址（系统控制区）
┌───────────────┐
│ TRAMPOLINE    │  ← 切换用代码
├───────────────┤
│ TRAPFRAME     │  ← 存寄存器
├───────────────┤
│ USYSCALL      │  ← 读 pid（新加）
└───────────────┘
↓
正常用户空间
```

为什么要这样放？不能随便放，因为：
1. 这些地址必须固定。用户程序会直接用USYSCALL这个地址，所以所有进程都要统一使用同一个固定地址，只能放在系统预留的区域。
2. 避免和用户内存冲突。如果随便放，可能覆盖堆、栈或mmap区域，导致程序崩溃。

`#define USYSCALL (TRAPFRAME - PGSIZE)`

意思就是USYSCALL放在TRAPFRAME的下面一页。PGSIZE是4096字节，也就是一页的大小。例如TRAMPOLINE是0xFFFFF000，那么TRAPFRAME就是0xFFFFE000（减一页），USYSCALL就是0xFFFFD000（再减一页），一页一页往下排。

**本质就是设计虚拟地址布局，把USYSCALL固定放在最高地址附近的一页，专门给用户程序读内核数据用。**

---

### 2.4 这个页里放的是什么

页里存放的是一个结构体 `struct usyscall`：

```c
struct usyscall {
  int pid;  // Process ID
};
```

目前它只有一个字段。这个字段在进程创建时由内核写入，此后只读。

------

## 三、实现步骤

实现 USYSCALL 需要在四个地方做修改：

```
① memlayout.h    添加 USYSCALL 地址定义和 struct usyscall
② proc.h         在 struct proc 里加一个字段保存指向这块物理页的指针
③ proc.c         分三处改：
      allocproc          ← 分配物理页，填入 pid
      proc_pagetable     ← 在用户页表里建立映射
      freeproc           ← 释放物理页
      proc_freepagetable ← 撤销映射
```

下面逐步说明每一处改动的原因和做法。

------

### 步骤一：在 memlayout.h 里加定义

**为什么要改这个文件：**

`memlayout.h` 是内核里专门放"内存布局相关常量"的头文件。`TRAMPOLINE`、`TRAPFRAME` 等固定虚拟地址都定义在这里。新增的 `USYSCALL` 地址也应该放在这里。

`struct usyscall` 同样放在这里，是因为内核代码（`proc.c`）和用户程序（`pgtbltest.c`）都需要用到这个结构体的定义，`memlayout.h` 是两边都会包含的头文件。

**加在哪行：**

找到下面这一行：

```c
#define TRAPFRAME (TRAMPOLINE - PGSIZE)
```

在它**后面**紧接着加：

```c
#define USYSCALL (TRAPFRAME - PGSIZE)

struct usyscall {
  int pid;  // Process ID
};
```

------

------

### 步骤二：在 proc.h 里给 struct proc 加字段

**为什么要改这个文件：**

`struct proc` 是每个进程的核心数据结构，里面存放这个进程私有的所有数据。

现在要给每个进程分配一块 usyscall 物理页，分配完之后必须有地方记住它的地址，这样进程退出时 `freeproc` 才能找到它并释放掉。

看 `trapframe` 是怎么做的：

```c
struct trapframe *trapframe; // data page for trampoline.S
```

trapframe 也是每个进程私有的一块物理页，地址就存在 `struct proc` 里。usyscall 物理页的生命周期和 trapframe 完全一样，存的位置也应该一样。

**加在哪行：**

找到 `struct proc` 里的这一行：

```c
  struct trapframe *trapframe; // data page for trampoline.S
```

在它后面加：

```c
  struct usyscall *usyscall;   // data page for faster syscalls
```

加完之后，`struct proc` 里同时有：

```
p->pid        → 这个进程的 PID，整数
p->usyscall   → 指向 usyscall 物理页的指针
```

usyscall 物理页里只有一个字段：

```c
struct usyscall {
  int pid;
};
```

所以把进程 PID 写进 usyscall 页的代码是：

```c
p->usyscall->pid      =    p->pid;
//     ↑                     ↑
// usyscall页里的pid字段    struct proc里的pid字段
```

两个 `p` 都是同一个 `struct proc *p`，只是访问的字段不同：左边通过 `usyscall` 指针访问物理页里的 `pid`，右边直接读 `struct proc` 里的 `pid`。

---

### 步骤三：在 allocproc 里分配物理页并填入 PID

`allocproc` 是每次创建新进程时执行的函数。

它负责**给新进程分配所有必要的资源**：trapframe 页、页表等。

USYSCALL 物理页也应该在这里分配。

**pid 什么时候才有值：**

先看 `allocproc` 目前的执行顺序：

```c
found:
  p->pid = allocpid();       // ← 先分配 pid，赋给 p->pid
  p->state = USED;

  // 分配 trapframe 页...
  if((p->trapframe = (struct trapframe *)kalloc()) == 0){
    ...
  }

  // 创建页表...
  p->pagetable = proc_pagetable(p);
  ...
```

可以看到：`获得pid号码` 发生在所有**内存分配**之前。

所以只要在 trapframe 分配之后分配 USYSCALL 页，`p->pid` 就已经有确定的值了，可以直接写进去。

**加在哪行：**

找到下面这一段：

```c
// Allocate a trapframe page.
// 为当前进程分配一页内存，用来存寄存器现场（trapframe）

if((p->trapframe = (struct trapframe *)kalloc()) == 0){
  // 调用 kalloc() 申请一页物理内存（4KB）
  // 返回值转成 struct trapframe *，赋给 p->trapframe
  // 如果返回 0，说明分配失败

  freeproc(p);
  // 回收该进程已经分配的资源（防止内存泄漏）

  release(&p->lock);
  // 释放进程锁（否则会死锁）

  return 0;
  // 返回失败，表示进程创建没成功
}
```

```
用户态
  │
  │  ecall
  ▼
CPU 硬件切换到 S 模式
  │
  ▼
TRAMPOLINE（uservec 入口）
  │
  │  保存 32 个寄存器 → trapframe
  │
  │  切换页表（用户 → 内核）
  ▼
usertrap()（C函数）
  │
  │  处理中断 / 系统调用
  ▼
usertrapret()
  │
  │  切换页表（内核 → 用户）
  ▼
TRAMPOLINE（userret）
  │
  │  从 trapframe 恢复 32 个寄存器
  ▼
sret
  │
  ▼
回到用户态
```

在它**后面**紧接着加：

```c
  // Allocate a usyscall page.
  if((p->usyscall = (struct usyscall *)kalloc()) == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  p->usyscall->pid = p->pid;
```

------

### 步骤四：在 proc_pagetable 里建立映射

**为什么要改这里：**

`proc_pagetable` 负责创建进程的用户页表，并在里面建立必要的映射。

```
建立映射 =

（如果需要）先分配物理页
+ 选择一个虚拟地址（通常是固定的）
+ 在页表里写入 VA → PA 的对应关系
```

TRAMPOLINE 和 TRAPFRAME 的映射都是在这里加的。USYSCALL 的映射也要在这里加。

```
p->usyscall
= 内核里分配的一块物理内存

USYSCALL
= 用户空间中的一个固定虚拟地址

proc_pagetable 做的事：
= 把这两个“连起来”
```

此时物理页已经在 `allocproc` 里分配好了，存在 `p->usyscall` 里。

`p->usyscall` 是内核的一个指针，它的值就是物理地址（因为 xv6 内核做直接映射，内核虚拟地址等于物理地址）。

`mappages` 接受的第三个参数是物理地址。所以直接把 `(uint64)p->usyscall` 传进去即可。

**权限位为什么是 `PTE_R | PTE_U` 而不包含 `PTE_W`：**

- `PTE_R`：用户程序需要能读出 pid，所以必须有读权限
- `PTE_U`：没有这一位，用户模式下的 CPU 无法访问这个页（即使有读权限也不行）
- 不加 `PTE_W`：这块页的内容由内核写入，用户不应该能改它

**加在哪行：**

找到 `proc_pagetable` 里已有的 TRAPFRAME 映射：

```
  if(mappages(pagetable, TRAPFRAME, PGSIZE,
              (uint64)(p->trapframe), PTE_R | PTE_W) < 0){
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }
```

注释版

```c
// 在用户页表中建立 TRAPFRAME 的映射
if(mappages(pagetable, TRAPFRAME, PGSIZE,   // pagetable：当前进程的用户页表
                                               // TRAPFRAME：固定虚拟地址（放 trapframe 的位置）
                                               // PGSIZE：映射一页大小
              (uint64)(p->trapframe),        // 物理地址：之前分配好的 trapframe 页
              PTE_R | PTE_W) < 0){           // 权限：可读 + 可写；<0 表示映射失败

    uvmunmap(pagetable, TRAMPOLINE, 1, 0);   // 回滚：取消之前已建立的 TRAMPOLINE 映射（1页）

    uvmfree(pagetable, 0);                   // 释放整个用户页表（初始化失败，不能继续用）

    return 0;                                // 返回失败（页表创建失败）
}
```

在它**后面**紧接着加：

```c
  if(mappages(pagetable, USYSCALL, PGSIZE,
              (uint64)(p->usyscall), PTE_R | PTE_U) < 0){
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmunmap(pagetable, TRAPFRAME, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }
```

**失败时为什么要撤销 TRAMPOLINE 和 TRAPFRAME 的映射：**

`proc_pagetable` 是从上到下依次建立映射的：

```
先映射 TRAMPOLINE
再映射 TRAPFRAME
再映射 USYSCALL  ← 如果这里失败
```

一旦 `mappages` 失败，说明页表树的某个节点分配不出来（内存耗尽）。这时必须把前面已经建好的映射全部撤销，并且释放页表本身。

如果不撤销，这些映射指向的中间页表节点就会泄漏，没人知道还有那些物理页被用着，永远无法回收。

所以失败时要按照反向顺序依次撤销：

```
如果 USYSCALL 映射失败 → 撤销 TRAMPOLINE + TRAPFRAME + 释放页表
```

**没有释放p->usyscall?**

```
allocproc()
  ├─ p->usyscall = kalloc()      ← 在这里分配
  ├─ p->pagetable = proc_pagetable(p)
  │        └─ 如果失败 → return 0
  ├─ if(p->pagetable == 0)
  │        └─ freeproc(p)        ← 在这里统一释放
```

那为什么**不在这里直接释放**？

```
proc_pagetable：
  只负责“页表”

freeproc：
  负责“进程所有资源释放”
```






------

### 步骤五：在 freeproc 里释放物理页

**为什么要改这里：**

`freeproc` 是进程退出时清理资源的地方。trapframe 的物理页在这里 `kfree`，USYSCALL 的物理页也要在这里 `kfree`。

**加在哪行：**

找到释放 trapframe 的代码：

```c
  if(p->trapframe)
    kfree((void*)p->trapframe);
  p->trapframe = 0;
```

在它**后面**紧接着加：

```c
  if(p->usyscall)
    kfree((void*)p->usyscall);
  p->usyscall = 0;
```

**为什么要加 `if(p->usyscall)` 这个判断：**

`freeproc` 不只在进程正常退出时被调用，在 `allocproc` 的中间步骤失败时也会被调用（作为回滚）。

如果 `allocproc` 在分配 usyscall 页**之前**就失败了，那么 `p->usyscall` 还是 0，直接 `kfree(0)` 会崩溃。

所以必须先判断指针是否为 0，再决定是否释放。这和 trapframe 的处理方式完全一致。

------

### 步骤六：在 proc_freepagetable 里撤销映射

**为什么要改这里：**

`proc_freepagetable` 在释放进程页表时调用，它的职责是先撤销所有特殊映射，再释放页表本身。

目前它处理了 TRAMPOLINE 和 TRAPFRAME：

```c
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}
```

USYSCALL 的映射也必须在这里撤销。

**注意 uvmunmap 的最后一个参数：**

`uvmunmap` 的第四个参数 `do_free` 控制"撤销映射时，是否同时释放对应的物理页"。

对于 TRAMPOLINE：`do_free = 0`，因为 trampoline 代码是静态的全局数据，不能释放。

对于 TRAPFRAME：`do_free = 0`，因为物理页已经在 `freeproc` 里用 `kfree` 释放过了，这里只撤销映射关系。

对于 USYSCALL：同样 `do_free = 0`，理由相同——物理页已经在 `freeproc` 里释放，这里只撤销映射。

**加在哪行：**

在 `proc_freepagetable` 里，`uvmunmap(pagetable, TRAPFRAME, 1, 0)` **后面**加：

```c
  uvmunmap(pagetable, USYSCALL, 1, 0);
```

------

## 四、完整代码

### memlayout.h（在原有内容后追加）

```c
#define USYSCALL (TRAPFRAME - PGSIZE)

struct usyscall {
  int pid;  // Process ID
};
```

------

### proc.h（struct proc 内添加一行）

```c
// Per-process state
struct proc {
  struct spinlock lock;

  // p->lock must be held when using these:
  enum procstate state;        // Process state
  void *chan;                  // If non-zero, sleeping on chan
  int killed;                  // If non-zero, have been killed
  int xstate;                  // Exit status to be returned to parent's wait
  int pid;                     // Process ID

  // wait_lock must be held when using this:
  struct proc *parent;         // Parent process

  // these are private to the process, so p->lock need not be held.
  uint64 kstack;               // Virtual address of kernel stack
  uint64 sz;                   // Size of process memory (bytes)
  pagetable_t pagetable;       // User page table
  struct trapframe *trapframe; // data page for trampoline.S
  struct usyscall *usyscall;   // data page for faster syscalls   ← 新增
  struct context context;      // swtch() here to run process
  struct file *ofile[NOFILE];  // Open files
  struct inode *cwd;           // Current directory
  char name[16];               // Process name (debugging)
};
```

------

### proc.c — allocproc（分配 usyscall 页的部分）

```c
found:
  p->pid = allocpid();
  p->state = USED;

  // Allocate a trapframe page.
  if((p->trapframe = (struct trapframe *)kalloc()) == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Allocate a usyscall page.               ← 新增
  if((p->usyscall = (struct usyscall *)kalloc()) == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  p->usyscall->pid = p->pid;                 ← 新增

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if(p->pagetable == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  ...
```

------

### proc.c — proc_pagetable（添加 USYSCALL 映射）

```c
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  pagetable = uvmcreate();
  if(pagetable == 0)
    return 0;

  // map the trampoline code at the highest user virtual address.
  if(mappages(pagetable, TRAMPOLINE, PGSIZE,
              (uint64)trampoline, PTE_R | PTE_X) < 0){
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page.
  if(mappages(pagetable, TRAPFRAME, PGSIZE,
              (uint64)(p->trapframe), PTE_R | PTE_W) < 0){
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the usyscall page just below the trapframe page.    ← 新增
  if(mappages(pagetable, USYSCALL, PGSIZE,
              (uint64)(p->usyscall), PTE_R | PTE_U) < 0){
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmunmap(pagetable, TRAPFRAME, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}
```

------

### proc.c — freeproc（释放 usyscall 物理页）

```c
static void
freeproc(struct proc *p)
{
  if(p->trapframe)
    kfree((void*)p->trapframe);
  p->trapframe = 0;

  if(p->usyscall)                         ← 新增
    kfree((void*)p->usyscall);            ← 新增
  p->usyscall = 0;                        ← 新增

  if(p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  ...
}
```

------

### proc.c — proc_freepagetable（撤销 USYSCALL 映射）

```c
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmunmap(pagetable, USYSCALL, 1, 0);   ← 新增
  uvmfree(pagetable, sz);
}
```

------

## 五、执行流程梳理

把六处修改之后的完整链路串起来看：

```
进程创建（allocproc）
│
├─ allocpid()        → p->pid 有了确定值
├─ kalloc()          → trapframe 物理页
├─ kalloc()          → usyscall 物理页，p->usyscall->pid = p->pid
└─ proc_pagetable()
       ├─ mappages(TRAMPOLINE, ...)  → trampoline 代码可执行
       ├─ mappages(TRAPFRAME, ...)   → trap 时保存寄存器用
       └─ mappages(USYSCALL, PTE_R|PTE_U, ...)  → 用户可读 pid

                        ↓

用户程序运行
├─ 需要 PID 时：struct usyscall *u = USYSCALL; u->pid
│  （直接内存读，无需 ecall，无需特权级切换）
│
└─ 需要其他系统调用时：正常走 ecall 路径

                        ↓

进程退出（freeproc）
├─ kfree(trapframe)
├─ kfree(usyscall)   ← 释放物理页，内存归还 kalloc 池
└─ proc_freepagetable()
       ├─ uvmunmap(TRAMPOLINE, do_free=0)
       ├─ uvmunmap(TRAPFRAME,  do_free=0)
       ├─ uvmunmap(USYSCALL,   do_free=0)  ← 撤销映射（物理页已在上面释放）
       └─ uvmfree()                         ← 释放页表本身
```

**do_free=0 的原因再强调一次：**

物理页（trapframe、usyscall）是在 `freeproc` 里用 `kfree` 释放的。

`proc_freepagetable` 比 `freeproc` 晚调用（`freeproc` 在内部调用 `proc_freepagetable`）。

所以 `uvmunmap` 调用时物理页已经被释放掉了，`do_free=1` 会导致重复释放，引发 panic。

------

## 六、如何运行和验证

### 6.1 确认在 pgtbl 分支

```bash
cd ~/xv6-labs-2024
git branch
```

应该看到 `* pgtbl`。如果不在，执行：

```bash
git checkout pgtbl
make clean
```

### 6.2 编译并启动 xv6

```bash
make qemu
```

### 6.3 运行测试

进入 xv6 shell 之后：

```
$ pgtbltest
```

任务一对应的测试叫 `ugetpid_test`。

正确实现后，你应该看到：

```
ugetpid_test starting
usyscall page is accessible
ugetpid_test: OK
```

关键输出是第二行 `usyscall page is accessible`——它表示：

- 用户程序访问了 `USYSCALL` 地址
- 没有产生 page fault（说明映射存在，权限正确）
- 读出的 pid 和 `getpid()` 系统调用返回的值一致

### 6.4 运行评分脚本

退出 QEMU（`Ctrl-A X`），然后：

```bash
make grade
```

或者只跑 Lab 3 的评分：

```bash
./grade-lab-pgtbl ugetpid
```

正确输出：

```
== Test ugetpid == ugetpid: OK (2.7s)
```

------

## 七、容易犯的错误

### 错误一：proc_freepagetable 里用了 do_free=1

```c
uvmunmap(pagetable, USYSCALL, 1, 1);  // ← 错误
```

这会导致内核 panic："freeing free page"。

原因：物理页已经在 `freeproc` 里用 `kfree` 释放掉了，这里再次释放就是重复释放。`do_free` 必须是 0。

------

### 错误二：proc_pagetable 失败路径里漏掉了清理 USYSCALL 映射

```c
  // 假设某段后续代码失败，只写了这些：
  if(some_later_mapping_fails){
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmunmap(pagetable, TRAPFRAME, 1, 0);
    // 漏掉了 uvmunmap(pagetable, USYSCALL, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }
```

这会在 `uvmfree` 时 panic，因为页表里还有一个有效的 USYSCALL 条目，`uvmfree` 发现它是有效的，但不知道是不是应该释放，行为未定义。

每一处 `mappages` 之后，失败路径里都必须配套 `uvmunmap`。

------

### 错误三：在 proc_pagetable 里映射之前 p->usyscall 还是 NULL

`proc_pagetable` 是在 `allocproc` 里调用的：

```c
// allocproc 里的顺序：
p->usyscall = (struct usyscall *)kalloc();  // ← 先分配
p->usyscall->pid = p->pid;
p->pagetable = proc_pagetable(p);           // ← 再建页表
```

如果你不小心把 usyscall 分配放在了 `proc_pagetable` 调用之后，那么 `proc_pagetable` 里的 `mappages` 拿到的 `p->usyscall` 就是 0，会把物理地址 0 映射进用户页表，后果是随机崩溃。

确认 usyscall 的 `kalloc` 必须在 `proc_pagetable` 调用之前完成。
