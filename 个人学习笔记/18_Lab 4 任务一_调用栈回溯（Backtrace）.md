# 第十八讲：Lab 4 任务一——调用栈回溯（Backtrace）

------

## 【章节导读】

**我们已经知道什么：**

在第17讲里，我们从"ra 只有一个寄存器、调用子函数时会被覆盖"这个事实出发，推导出了每个函数进入时必须把 ra 和调用者的 fp 存进自己的栈帧。通过 A→B→C 的完整追踪，确认了固定布局：`fp - 8` 处存的是"B 中调用 C 之后下一条指令的地址"（即 C 执行完 `ret` 后 CPU 跳到哪里），`fp - 16` 处存的是上层帧的 fp。三个帧通过 `fp - 16` 形成一条链：

```
C 的 fp
  │
  ├─ fp - 8  → B 中 call C 之后的下一条指令地址
  └─ fp - 16 → B 的 fp
                 │
                 ├─ fp - 8  → A 中 call B 之后的下一条指令地址
                 └─ fp - 16 → A 的 fp
                                │
                                ├─ fp - 8  → 调用 A 的函数中 call A 之后的下一条指令地址
                                └─ fp - 16 → 更上层的 fp
```

我们还知道：fp 就是 s0 寄存器的值。在第16讲里，`usertrapret()` 的源码里出现了 `p->kstack + PGSIZE`，这是内核栈顶的地址，每个进程的内核栈只占一页（PGSIZE = 4096 字节）。在第15讲里，我们见过 `PGROUNDUP` 这个宏，它把一个地址向上取整到页边界。

**我们还不知道的：**

知道了这条链，还有两个具体问题没有解决。

第一个：fp 是 s0 寄存器的值，但 C 语言本身没有"读某个寄存器"的语法。我们在第16讲的 `usertrap()` 源码里见过 `r_scause()`、`r_sepc()` 这类读寄存器的函数，它们都来自 `kernel/riscv.h`。但我们还不知道 `riscv.h` 里是否为 s0 也提供了同样的封装，以及如果没有，应该怎么自己添加一个。

第二个：沿链往上爬需要一个终止条件——fp 走出内核栈所在的那一页就该停。要判断这件事，需要知道"这一页的上边界是多少"，以及怎么用代码表达这个判断。

**这一章要解决什么问题：**

把上面两个问题解决掉，再与第17讲建立的链式结构合在一起，实现 `backtrace()` 函数。

**讲解思路：**

先解决"怎么在 C 里读 s0"——包括检查 `riscv.h` 里是否已经有对应封装、没有的话该怎么仿照 `r_sp()` 自己写一个；再解决"怎么判断 fp 走出了内核栈这一页"；然后把两个答案和第17讲的结论合在一起写出完整代码；最后说明需要改动哪四个文件。

**学完之后我们能做到的：**

能说清楚 `backtrace()` 每一行代码的来源，完整实现并验证通过测试。

------

## 一、第一个问题：怎么在 C 里读出 s0 寄存器的值

在第16讲里，我们第一次看到了 `usertrap()` 的完整源码，里面用到了这样的调用：

```c
p->trapframe->epc = r_sepc();
// ...
if(r_scause() == 8){
```

这两个函数——`r_sepc()` 读 sepc 寄存器，`r_scause()` 读 scause 寄存器——都来自 `kernel/riscv.h`。现在问题是：`riscv.h` 是否也为读 s0 寄存器提供了同样的封装？

查看 `traps` 分支的 `kernel/riscv.h`，找不到这样的函数。这个分支的起点是裸仓库，尚未加入 `r_fp()`。但我们可以参照已有的封装自己添加一个。

在 `riscv.h` 里，`r_sp()` 长这样：

```c
static inline uint64
r_sp()
{
  uint64 x;
  asm volatile("mv %0, sp" : "=r" (x) );
  return x;
}
```

它用一条内联汇编指令 `mv %0, sp` 把 sp 的当前值读进 `x`，然后返回。读 s0 的逻辑完全相同，只需把寄存器名换掉：

```c
static inline uint64
r_fp()
{
  uint64 x;
  asm volatile("mv %0, s0" : "=r" (x) );
  return x;
}
```

这个函数要加在 `riscv.h` 里 `r_sp()` 的紧后面、`r_tp()` 的紧前面。这个位置是按照寄存器用途分组放置的惯例——`sp`、`fp`、`tp`、`ra` 都是通用寄存器里的特殊用途寄存器，集中放在一起。

需要注意一件事：**在 `backtrace()` 函数体内调用 `r_fp()`，读出的是 `backtrace()` 自己这一帧的 fp，而不是调用者的 fp。** 这正是我们想要的——`backtrace()` 自己的 fp 就是从第17讲的链条里开始爬的起点。

------

## 二、第二个问题：什么时候停止

我们知道每个进程的内核栈只有一页（`kstack` 到 `kstack + PGSIZE`）。第17讲里 A→B→C 的例子展示了：每次取 `fp - 16` 的值作为新的 fp，新 fp 的地址比当前 fp 更高（更靠近栈顶）。一旦 fp 走出这一页，就没有更多的内核帧了。

现在要把"走出这一页"这个判断写成具体的代码。

进入 `backtrace()` 时，先对初始 fp 求一次页上边界，得到内核栈所在页的上边界值。之后每走一步，就对当前 fp 求同样的页上边界，如果结果仍等于初始值，说明 fp 还在这一页里；一旦不等，说明 fp 已经越出去了，停止循环。

求"某个地址所在页的上边界"，用的就是第15讲里出现过的 `PGROUNDUP` 宏：

```c
#define PGROUNDUP(sz)  (((sz)+PGSIZE-1) & ~(PGSIZE-1))
```

`PGROUNDUP(addr)` 返回大于等于 `addr` 的最近的 PGSIZE 整数倍。用第17讲的具体地址验证一下：

```
初始 fp = 0x87FFEFC0（C 的 fp）
PGROUNDUP(0x87FFEFC0) = 0x87FFF000   ← top，内核栈的上边界

第1轮后：fp = 0x87FFEFE0（B 的 fp）
PGROUNDUP(0x87FFEFE0) = 0x87FFF000 == top → 继续

第2轮后：fp = 0x87FFF000（A 的 fp）
PGROUNDUP(0x87FFF000) = 0x87FFF000 == top → 继续

第3轮后：fp = 0x87FFF020（调用 A 的函数的 fp，已超出这一页）
PGROUNDUP(0x87FFF020) = 0x88000000 ≠ top → 停止
```

终止条件的写法是：

```c
uint64 top = PGROUNDUP(fp);       // 进入时求一次，之后不变
while (PGROUNDUP(fp) == top) {    // 每轮检查 fp 是否仍在同一页
    ...
}
```

------

## 三、完整实现

两个问题都解决了。把它们和第17讲的结论——"沿 `fp - 16` 往上走，每次打印 `fp - 8` 处的值"——合在一起：

```c
void
backtrace(void)
{
  uint64 fp = r_fp();              // 读出 backtrace() 自己这一帧的 fp（s0 的值）
  uint64 top = PGROUNDUP(fp);      // 内核栈所在页的上边界，作为循环终止标志
  printf("backtrace:\n");
  while (PGROUNDUP(fp) == top) {   // fp 还在内核栈这一页里，继续往上爬
    printf("%p\n", (void *)(*(uint64 *)(fp - 8)));  // 打印 fp-8 处的值（返回地址）
    fp = *(uint64 *)(fp - 16);                      // 取出 fp-16 处的值作为新的 fp（上层帧的 fp）
  }
}
```

关于 `printf("%p\n", ...)` 这里的写法需要说明一点：xv6 在 `defs.h` 里给 `printf` 加了 GCC 格式检查属性，`%p` 在 GCC 标准检查下要求传入 `void *` 类型。我们从内存里读出的值是 `uint64`，所以要写 `(void *)(*(uint64 *)(fp - 8))` 做一次强制转换，否则编译器会报错拒绝编译。这个转换不改变任何实际数值，只是告诉编译器"这个 64 位整数要当指针看"。

用第17讲追踪到的状态完整走一遍，验证逻辑正确：

```
进入：fp = 0x87FFEFC0，top = 0x87FFF000

第1轮：PGROUNDUP(0x87FFEFC0) = 0x87FFF000 == top → 继续
       打印 *(fp - 8) = 0x0000201C（B 中 call C 之后的下一条指令地址）
       fp ← *(fp - 16) = 0x87FFEFE0（B 的 fp）

第2轮：PGROUNDUP(0x87FFEFE0) = 0x87FFF000 == top → 继续
       打印 *(fp - 8) = 0x0000100C（A 中 call B 之后的下一条指令地址）
       fp ← *(fp - 16) = 0x87FFF000（A 的 fp）

第3轮：PGROUNDUP(0x87FFF000) = 0x87FFF000 == top → 继续
       打印 *(fp - 8) = 0x00000500（调用 A 的函数中 call A 之后的下一条指令地址）
       fp ← *(fp - 16) = 0x87FFF020（更上层的 fp，已超出这一页）

第4轮：PGROUNDUP(0x87FFF020) = 0x88000000 ≠ top → 停止
```

结果与第17讲追踪的调用链完全吻合。

------

## 四、改动落到四个文件里

### 改动一：`kernel/riscv.h` 新增 `r_fp()`

`riscv.h` 在 `traps` 分支的初始状态里没有读 s0 的封装函数。找到文件里 `r_sp()` 的定义，在它的紧后面插入：

```c
static inline uint64
r_fp()
{
  uint64 x;
  asm volatile("mv %0, s0" : "=r" (x) );
  return x;
}
```

插入位置紧接 `r_sp()` 的右大括号之后、`// read and write tp` 注释之前。位置放错了不影响编译，但按照 xv6 惯例这几个通用寄存器读取函数集中放在一起。

------

### 改动二：`kernel/printf.c` 末尾添加 `backtrace()`

`backtrace()` 的核心功能是把一系列地址打印出来，每打印一个地址就调用一次 `printf()`。`printf()` 定义在 `kernel/printf.c` 里。

在 xv6 的内核里，一个函数放在哪个文件，通常由它最核心的依赖决定。`backtrace()` 离不开 `printf()`，而 `printf()` 就在 `printf.c` 里——把 `backtrace()` 放进同一个文件，`printf()` 直接可用，不需要任何额外的声明或引入。

除此之外，`backtrace()` 还需要 `r_fp()` 和 `PGROUNDUP`。查看 `printf.c` 开头的 `#include` 列表，第14行已经有：

```c
#include "riscv.h"
```

`r_fp()` 和 `PGROUNDUP` 都在 `riscv.h` 里，不需要再多加任何头文件。

在 `printf.c` 末尾追加 `backtrace()` 的完整定义即可。

------

### 改动三：`kernel/sysproc.c` 的 `sys_sleep()` 里插入调用

实现完 `backtrace()` 之后，需要找一个地方调用它来验证它能正确打印内核调用链。

我们在 Lab 2 概览和 Lab 4 概览里已经完整追踪过 `sleep` 的内核路径：用户程序调用 `sleep`，执行 `ecall`，CPU 跳入 `usertrap()`，`usertrap()` 调用 `syscall()`，`syscall()` 根据系统调用编号调用 `sys_sleep()`。这条路径经过了三层内核函数，是任何一次 `sleep` 调用必然经过的完整入口路径。

`backtrace()` 打印的是它被调用那一刻内核栈上的所有帧。我们想验证的正是这条入口路径，所以要在这条路径走完、还没有发生任何其他函数调用的时刻触发 `backtrace()`——也就是刚进入 `sys_sleep()` 的那一刻。如果放在 `sys_sleep()` 内部的 `acquire()`、`sleep()` 等调用之后，那一刻栈上还压着这些函数的帧，打印出来的结果就多了不属于入口路径的内容。放在最开头，栈上只有 `usertrap()`、`syscall()`、`sys_sleep()` 这三层帧，打印出来的正好就是我们想验证的这条完整入口路径。

在 `argint(0, &n)` 之前插入 `backtrace()`：

```c
uint64
sys_sleep(void)
{
  int n;
  uint ticks0;

  backtrace();      // ← 新增

  argint(0, &n);
  if(n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while(ticks - ticks0 < n){
    if(killed(myproc())){
      release(&tickslock);
      return -1;
    }
    sleep(&ticks, &tickslock);
  }
  release(&tickslock);
  return 0;
}
```

------

### 改动四：`kernel/defs.h` 的 printf.c 分区新增声明

`backtrace()` 定义在 `printf.c`，调用它的 `sys_sleep()` 在 `sysproc.c` 里，是两个不同的编译单元。C 编译器逐文件独立编译，编译 `sysproc.c` 时看不到 `printf.c` 的内容，没有声明就会报"隐式声明"错误。

在 Lab 2 的 `sysinfo` 里我们处理过完全相同的情况：`kfreemem()` 定义在 `kalloc.c`，调用它的是 `sysproc.c`，解决方法是在 `defs.h` 里加声明。`defs.h` 被所有内核文件包含，在这里集中声明是 xv6 的标准做法。

找到 `defs.h` 里 printf.c 分区的这三行：

```c
// printf.c
int             printf(char*, ...) __attribute__ ((format (printf, 1, 2)));
void            panic(char*) __attribute__((noreturn));
void            printfinit(void);
```

在 `printfinit` 之后加一行：

```c
void            backtrace(void);
```

------

## 五、测试

四处改动完成后，在 xv6 根目录重新编译并启动：

```bash
make qemu
```

启动后在 xv6 shell 里运行：

```bash
$ bttest
```

正常情况下会看到：

```
backtrace:
0x0000000080002d28
0x0000000080002bf8
0x00000000800033f8
```

在 Linux 终端里用 `addr2line` 把地址还原成函数名：

```bash
addr2line -e kernel/kernel 0x0000000080002d28
```

如果输出里能看到 `sys_sleep`、`syscall`、`usertrap` 等函数名，说明 `backtrace()` 工作正常，从用户调用 `sleep` 到 `sys_sleep` 的完整内核调用链被成功回溯出来了。