------

# 第十六讲：Lab 4 整体概览——Traps（陷入机制）

------

## 【章节导读】

**你已经知道什么：**

在 Lab 2 的整体概览里，我们追踪了一个系统调用的完整路径。当用户程序执行 `ecall` 指令时，CPU 从用户模式切换到内核模式，跳转到 `stvec` 寄存器记录的地址，最终进入 `usertrap()` 函数。`usertrap()` 读取 `scause` 寄存器，判断原因是系统调用（值为 8）还是其他情况，再分别处理。

在 Lab 3 里，我们知道了 `struct proc` 里有一个 `trapframe` 字段，它存的是用户程序的所有寄存器。我们还知道，用户地址空间最顶部有两个固定映射：`TRAMPOLINE` 页和 `TRAPFRAME` 页，这两个地址是在进程创建时就写入用户页表的。

**你还不知道的：**

我们一直知道 `ecall` 之后 CPU 会跳到 `stvec`，但 `stvec` 到底指向哪里？在那里执行的是什么代码？它是怎么把用户寄存器保存到 `trapframe` 里、再切换到内核栈、最终调用 `usertrap()` 的？

同样，`usertrap()` 处理完之后，CPU 是怎么回到用户空间的？回去的时候做了哪些准备？

这两段——**进入内核的路**和**返回用户空间的路**——正是 Lab 4 要彻底讲清楚的。

**这一章要解决什么问题：**

把 `ecall` 之后到 `usertrap()` 之前、以及 `usertrap()` 返回之后到用户程序继续执行之前，这两段过渡过程的每一步都讲清楚。

这两段过渡被称为**陷入（trap）机制**。Lab 4 的两个任务都建立在彻底理解这套机制之上：

- 任务一（backtrace）要求我们理解函数调用时栈帧是怎么组织的，从而能沿着调用链往上找。
- 任务二（alarm）要求我们在"返回用户空间"这条路上做手脚：在真正返回之前，先把控制权交给一个用户提供的函数。

**讲解思路：**

在 Lab 2 里，我们知道 `ecall` 执行后 CPU 跳到 `stvec`，最终进入 `usertrap()`——但中间那段跳转过程从来没有展开过。在 Lab 3 里，我们见过 `trapframe` 的字段列表，也知道 `TRAMPOLINE` 页被同时映射在用户页表和内核页表里——但当时没有解释它为什么存在。

这两个遗留的问题，正是 Lab 4 要回答的：`ecall` 之后、进入 `usertrap()` 之前，中间那段代码做了什么？`usertrap()` 处理完之后，CPU 怎么回到用户空间？

`TRAMPOLINE` 的特殊映射又是为了解决什么问题？

把这两段过渡讲清楚之后，再说明 Lab 4 的两个任务各自在哪个环节切入、要实现什么功能。

**学完之后你能做到的：**

能说清楚一个 trap 从触发到返回的完整过程，每一步是谁做的、为什么必须在那个时机做。这是 Lab 4 两个任务的共同基础，也是后续 Lab 5（COW fork）和 Lab 6（多线程）的前置理解。

------

## 一、我们已经知道的那张图

在 Lab 2 里，我们画过这样一条路径：

```
用户程序
  │
  │  调用 sleep(n)
  ▼
user/usys.S 里的 sleep 函数桩
  │  将系统调用编号放入 a7 寄存器
  │  执行 ecall 指令
  ▼
CPU 切换到 S 模式，跳到 stvec
  ▼
usertrap()
  │  读 scause，判断原因
  │  scause == 8 → 调用 syscall()
  ▼
具体系统调用函数（如 sys_sleep）
```

这张图当时已经足够理解"为什么需要在五六个文件里同时改"。

但现在我们面对一个新的问题：**这张图中间跳过了两段关键内容**。

第一段跳过的地方是：CPU 跳到 `stvec` 之后，`stvec` 指向的是什么？在那里执行的代码做了什么，才能最终调用到 `usertrap()` 这个 C 函数？

第二段跳过的地方是：`usertrap()` 处理完之后，怎么回到用户空间？

把这两段补进去，图才完整。下面我们一段一段来填。

------

## 二、背景知识：ecall 执行时 CPU 到底做了什么

我们在 Lab 2 里知道 `ecall` 会触发模式切换，但没有细说 CPU 在执行 `ecall` 这条指令的时候，到底改了哪些东西。现在需要把这三件事说清楚，因为后面 `uservec` 的设计完全是围绕它们来的。

```asm
sleep:
  li a7, SYS_sleep   # 把系统调用编号放入 a7
  ecall              # 执行到这条指令后，以下三件事由 CPU 硬件完成：
                     #   1. 切换到 S-mode
                     #   2. 当前 PC 存入 sepc
                     #   3. PC 跳到 stvec 的值
  ret                # ecall 返回后才执行这行（返回用户空间之后）
```

`ecall` 执行时，CPU 硬件自动完成三件事：

**第一件：切换特权级。** CPU 从用户模式（U-mode）切换到内核模式（S-mode）。切换之后，CPU 有权访问之前在用户模式下被禁止访问的特权寄存器和内核内存。

**第二件：把当前 PC 保存到 sepc 寄存器。** `sepc`（Supervisor Exception Program Counter）记录的是触发 trap 时用户程序正在执行的那条指令的地址——也就是 `ecall` 这条指令本身的地址。将来返回用户空间时，从 `sepc` 里读出这个地址，就知道要回到哪里。

**第三件：跳转到 stvec 寄存器存的地址。** `stvec`（Supervisor Trap-Vector Base Address）里存的是 trap 入口地址。CPU 把 PC 改成 `stvec` 的值，从那里继续执行。

注意 CPU **不做**的事情：它不保存任何通用寄存器（`a0`、`a1`……`t0`……`s0`……），不切换页表，不切换栈指针。切换特权级之后，CPU 继续用的还是用户程序的页表、用户程序的栈、用户程序留下的寄存器值。

这就产生了一个问题——

------

## 三、为什么 `stvec` 不能直接指向 `usertrap()`

`usertrap()` 是一个 C 函数。C 函数要能运行，需要满足三个条件：

1. 可以使用寄存器——但此时寄存器里全是用户程序留下的值，如果直接在上面运行，用户的值就被覆盖了，永远找不回来。
2. 有一个可用的栈——`sp` 寄存器现在指向用户栈，内核不信任这个栈，不能在上面运行内核代码。
3. 使用的是内核页表——内核的代码和数据全部通过内核页表映射，此时用的还是用户页表，内核里大量地址根本无法访问。

所以 `ecall` 之后，三个必要条件一个都不满足。**在进入 C 函数之前，必须先有一段汇编代码，把这三件事都准备好。**

这段汇编代码叫 `uservec`，它存在 `kernel/trampoline.S` 文件里，`stvec` 就指向它。

------

## 四、`uservec` 面对的第一个难题：在哪里保存寄存器

`uservec` 需要保存所有用户寄存器，才能让内核代码自由使用这些寄存器。

但是保存寄存器本身就需要用寄存器。要执行一条"把 `a0` 存到内存某处"的指令，你至少需要一个寄存器来存那个"内存某处"的地址——否则没有办法算出目标地址。

此时所有寄存器里装的都是用户程序的值，覆盖任何一个都会造成数据丢失。

xv6 的解决方案是：在进入 `uservec` 之前，先用一条专门的 RISC-V 指令 `csrrw`，把 `a0` 和 `sscratch` 寄存器的内容对调。

`sscratch` 是 RISC-V 的一个特殊寄存器，由内核控制，用户程序无法访问。在用户程序每次进入内核之前，内核会事先把 `trapframe` 页面的地址存进 `sscratch`。

执行 `csrrw a0, sscratch, a0` 之后：

```
交换前：a0 = 用户程序的 a0 值，sscratch = trapframe 地址
交换后：a0 = trapframe 地址，sscratch = 用户程序的 a0 值
```

对应到源码就是 `uservec` 的第一条指令：

```asm
# kernel/trampoline.S
uservec:
    csrrw a0, sscratch, a0
    # 执行后：a0 = trapframe 地址，sscratch = 用户程序原来的 a0 值
```

现在 `a0` 里有了 `trapframe` 的地址，可以把所有寄存器逐一存进去。对照 `proc.h` 里 `struct trapframe` 各字段前面的偏移量注释，`uservec` 用 `sd` 指令逐一写入：

```asm
    sd ra,  40(a0)    # trapframe->ra，偏移 40
    sd sp,  48(a0)    # trapframe->sp，偏移 48
    sd gp,  56(a0)    # trapframe->gp，偏移 56
    sd tp,  64(a0)    # trapframe->tp，偏移 64
    sd t0,  72(a0)
    sd t1,  80(a0)
    sd t2,  88(a0)
    sd s0,  96(a0)
    sd s1, 104(a0)
    # 注意：此处跳过 a0 自身——用户的 a0 现在在 sscratch 里，下面单独处理
    sd a1, 120(a0)
    sd a2, 128(a0)
    # ... 其余寄存器依次类推 ...
    sd t6, 280(a0)
```

`a0` 原本的值存在 `sscratch` 里，最后再把 `sscratch` 读出来，也存进 `trapframe` 对应的槽位：

```asm
    csrr t0, sscratch     # 把 sscratch（= 用户的 a0）读到 t0
                          # 此时 t0 已经在上面存过了，可以放心覆盖
    sd   t0, 112(a0)      # 存到 trapframe->a0，偏移 112
```

这些偏移量不是随意选取的，它们和 `proc.h` 里 `struct trapframe` 各字段前面的注释数字完全对应——汇编按偏移直接存取，不需要任何额外计算。

`trapframe` 就是你在 `proc.h` 里见过的那个结构，它有 32 个通用寄存器的槽位，还有几个内核需要预先填好的字段（内核页表地址、内核栈顶地址、内核 trap 入口地址）。

------

## 五、`uservec` 面对的第二个难题：怎么切换页表

把寄存器保存到 `trapframe` 之后，`uservec` 需要把页表从用户页表切换到内核页表。切换方法是向 `satp` 寄存器写入内核页表的物理地址。

但这里有一个微妙的问题：切换 `satp` 是一条指令，这条指令执行之后，下一条指令的地址还是在原来的 PC 继续往下走。

如果下一条指令的地址在切换后的内核页表里找不到，CPU 就会立刻出错。

换句话说：切换页表之前和切换页表之后，`uservec` 的代码必须在两套页表里都能被访问到，而且映射到同一块物理内存。

这就是 `TRAMPOLINE` 页存在的原因。

你在 Lab 3 里已经见过这个地址：`TRAMPOLINE = MAXVA - PGSIZE`，它是用户地址空间最顶部的一页。内核在建立用户页表时，会把这个虚拟地址映射到 `trampoline.S` 编译后所在的那块物理内存。内核自己的页表里，同样的虚拟地址 `TRAMPOLINE` 也映射到同一块物理内存：

```
用户虚拟地址空间                              内核虚拟地址空间
低地址 0x00000000                            低地址 0x00000000
  │                                            │
  ▼                                            ▼
┌─────────────────────┐                      ┌─────────────────────┐
│   代码段 / 数据段     │                      │   内核代码 / 数据    │
├─────────────────────┤                      ├─────────────────────┤
│   堆 (heap)         │                      │   内核堆栈           │
├─────────────────────┤                      ├─────────────────────┤
│   栈 (stack)        │                      │   设备映射 (MMIO)   │
├─────────────────────┤                      ├─────────────────────┤
│   ...               │                      │   ...               │
├─────────────────────┤                      ├─────────────────────┤
│   USYSCALL          │                      │                     │
├─────────────────────┤                      │                     │
│   TRAPFRAME         │                      │                     │
├─────────────────────┤                      ├─────────────────────┤
│   TRAMPOLINE        │─────────────┐  ┌────▶│   TRAMPOLINE        │
└─────────────────────┘             │  │     └─────────────────────┘
  │                                 ▼  ▼            │
  ▼                          ┌────────────┐         ▼
MAXVA                        │  物理内存   │       MAXVA
                             │ trampoline │
                             │    代码     │
                             └────────────┘
```

这样，当 `uservec` 执行切换 `satp` 那条指令时，PC 的变化过程如下：

```
切换前：PC 指向 TRAMPOLINE 页内某条指令
        → 用用户页表查 TRAMPOLINE → 找到 trampoline 物理页 → 正常执行

执行 csrw satp, t1（写入内核页表）

切换后：PC 仍指向 TRAMPOLINE 页内下一条指令（虚拟地址仍在这一页范围内）
        → 用内核页表查 TRAMPOLINE → 同样找到 trampoline 物理页 → 继续正常执行
```

PC 的虚拟地址没有跳变，变的只是翻译它所用的页表。因为两套页表都把 `TRAMPOLINE` 映射到同一块物理内存，切换前后找到的是同一段代码，执行不中断。

对应到源码，切换页表那一步是：

```asm
# kernel/trampoline.S（节选，在保存完所有寄存器之后）

    ld t0, 0(a0)        # 从 trapframe->kernel_satp（偏移 0）读出内核页表地址
    csrw satp, t0       # 写入 satp，切换到内核页表
    sfence.vma zero, zero  # 刷新 TLB，让新页表立即生效
    # 下一条指令仍在 TRAMPOLINE 虚拟地址上，内核页表里同样有这个映射，不会出错
```

"Trampoline"（蹦床）这个名字的由来就在这里：这段代码是从用户地址空间"弹"到内核地址空间的那一跳。

------

## 六、`uservec` 的完整工作顺序

在 `uservec` 第一条指令执行之前，有一件事已经由内核提前准备好了。每次从内核返回用户空间时，`usertrapret()` 都会把 `stvec` 设置成 `uservec` 在 TRAMPOLINE 页内的地址：

```c
// kernel/trap.c，usertrapret() 里
uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
w_stvec(trampoline_uservec);
```

>这三个变量的含义差别很大，需要分开说清楚。
>
>`trampoline` 和 `uservec` 都在 `trap.c` 里用 `extern` 声明过：
>
>```c
>extern char trampoline[], uservec[], userret[];
>```
>
>这两个名字来自 `trampoline.S` 里的汇编标签。在 C 里引用一个汇编标签，拿到的是该标签在**内核链接地址空间里的地址**——也就是这段代码被编译链接后实际坐落的物理地址附近的位置。
>
>- `trampoline`：`trampoline.S` 这段代码的起始地址（第一个字节的地址）
>- `uservec`：`uservec` 标签所在的地址，即 `uservec` 第一条指令的地址
>
>`uservec - trampoline` 做的是两个链接地址相减，得到的是 `uservec` 距离这段代码开头有多少字节，也就是它在这一物理页内的字节偏移量。
>
>`TRAMPOLINE` 是定义在 `memlayout.h` 里的虚拟地址常量：
>
>```c
>#define TRAMPOLINE (MAXVA - PGSIZE)
>```
>
>它是用户页表和内核页表里映射这段代码所用的虚拟地址，也就是这段代码在虚拟地址空间里的起点。
>
>所以 `TRAMPOLINE + (uservec - trampoline)` 的含义是：从这段代码在虚拟地址空间里的起点，加上 `uservec` 在页内的字节偏移，得到的就是 `uservec` 第一条指令在虚拟地址空间里的位置。把这个值写入 `stvec`，`ecall` 触发时 CPU 就会精确跳到 `uservec` 的入口。

`w_stvec()` 的作用是向 `stvec` 寄存器写值，定义在 `riscv.h` 里：

```c
static inline void
w_stvec(uint64 x)
{
  asm volatile("csrw stvec, %0" : : "r" (x));
}
```

`stvec` 就是第二节里讲 `ecall` 三件事时提到的那个寄存器——CPU 执行 `ecall` 时，会把 PC 跳到 `stvec` 存的地址。

所以当用户程序执行 `ecall`，CPU 硬件把 PC 改成 `stvec` 的值，PC 就直接落在了 TRAMPOLINE 页内的 `uservec` 入口。从这一刻起，一直到 `uservec` 最后的 `jr t0` 跳走，PC 始终在 TRAMPOLINE 页内移动，从未离开过这一页。这就是 `csrw satp` 切换页表之后下一条指令仍能被内核页表寻址的原因。

把上面两个难题的解法合在一起，对照源码，`uservec` 完整的执行顺序是：

```asm
# kernel/trampoline.S

uservec:
    # ① 换出 a0，拿到 trapframe 地址
    csrrw a0, sscratch, a0

    # ② 把全部通用寄存器存入 trapframe
    sd ra,  40(a0)
    sd sp,  48(a0)
    # ... 其余寄存器 ...
    sd t6, 280(a0)
    csrr t0, sscratch       # 读回用户的 a0（之前换到 sscratch 里的）
    sd t0, 112(a0)          # 存到 trapframe->a0

    # ③ 切换到内核栈
    ld sp, 8(a0)            # trapframe->kernel_sp（偏移 8）→ sp

    # ④ 切换到内核页表
    ld t0, 0(a0)            # trapframe->kernel_satp（偏移 0）→ t0
    csrw satp, t0           # 写入 satp，切换页表
    sfence.vma zero, zero   # 刷新 TLB

    # ⑤ 跳转到 usertrap()
    ld t0, 16(a0)           # trapframe->kernel_trap（偏移 16）= usertrap 地址
    jr t0                   # 跳过去，三个条件全部满足，可以运行 C 函数了
```

>需要解释两件事：这些值从哪里来，以及为什么改这两个寄存器就等于完成了切换。
>
>**③ 切换内核栈：**
>
>`sp` 寄存器就是栈指针，CPU 做任何涉及栈的操作（函数调用、局部变量分配）都以 `sp` 的值作为当前栈的位置。所以"切换到内核栈"不需要任何复杂操作——把内核栈顶地址写入 `sp`，切换就完成了。`ld sp, 8(a0)` 做的正是这件事，从 `trapframe->kernel_sp` 读出内核栈顶地址，写入 `sp`。
>
>**④ 切换页表：**
>
>MMU 做地址翻译时，查的就是 `satp` 寄存器指向的页表。`csrw satp, t0` 把内核页表地址写入 `satp`，从这条指令之后，MMU 翻译任何地址用的都是内核页表，切换就完成了。
>
>`sfence.vma` 是必须紧跟在后面的一条指令，因为 CPU 有 TLB 缓存之前的翻译结果，不刷新的话 MMU 可能还在用旧页表的缓存结果，`sfence.vma zero, zero` 强制清空 TLB，让新页表立即生效。
>
>**这两个值从哪里来：**
>
>`trapframe->kernel_sp` 和 `trapframe->kernel_satp` 不是 `uservec` 自己填的，而是内核在每次返回用户空间之前，由 `usertrapret()` 提前写进去的：
>
>```c
>// kernel/trap.c，usertrapret() 里
>p->trapframe->kernel_satp = r_satp();         // 当前内核页表地址
>p->trapframe->kernel_sp = p->kstack + PGSIZE; // 内核栈顶地址
>p->trapframe->kernel_trap = (uint64)usertrap; // usertrap() 地址
>```
>
>所以 `uservec` 只管从 `trapframe` 里把这些值读出来用，不需要自己计算。内核每次把用户程序放回去之前，都会把这三个值刷新一遍，保证下次 trap 进来时数据是准确的。

进入 `usertrap()` 时，用户程序的全部状态已经安全保存在 `trapframe` 里，内核有了自己的栈和页表，可以自由运行。

------

## 七、`usertrap()` 做什么

进入 `usertrap()` 之后，我们在 Lab 2 里已经知道它的核心逻辑：读 `scause`，判断 trap 的来源。

现在补充几个之前跳过的细节：

第一，`usertrap()` 进来的第一件事是把 `stvec` 改成内核 trap 的入口 `kernelvec`。这是因为：此时已经在内核里运行了，如果在内核里再发生 trap（比如内核代码触发了某种异常），应该走内核自己的处理路径，而不是走 `uservec` 这条用户路径。

第二，`usertrap()` 立刻把 `sepc` 读出来保存到 `trapframe->epc`。这是因为如果中途发生了另一个 trap，`sepc` 会被覆盖成新的值，原来的用户 PC 就丢了。

第三，`scause` 的取值含义：

```
scause == 8          → 系统调用（ecall from U-mode）
scause 最高位为 1    → 中断（如定时器中断、设备中断）
其他值               → 异常（如页错误、非法指令）
```

处理完之后，`usertrap()` 最后调用 `usertrapret()`，开始返回用户空间。

------

## 八、返回路径：`usertrapret()` 和 `userret`

返回用户空间的过程和进入内核的过程是对称的，但顺序相反。

**`usertrapret()` 在 C 环境里做准备工作：**

```
① 关中断
   （避免在切换 stvec 的间隙里发生中断走错路径）

② 把 stvec 改回 uservec 的地址
   （下次从用户空间 trap 进来，走的又是 uservec 这条路）

③ 把内核页表、内核栈顶、usertrap 地址等写入 trapframe
   （为下次 uservec 运行时的步骤③④⑤准备好数据）

④ 设置 sstatus 寄存器：
   把 SPP 位清 0（表示 sret 之后回到 U-mode）
   把 SPIE 位置 1（表示回到用户空间后允许中断）

⑤ 把 trapframe->epc 写入 sepc
   （sret 指令会从 sepc 读地址，跳回用户程序的那条指令）

⑥ 计算出 userret 在 TRAMPOLINE 页里的地址，跳过去
   （原因和 uservec 一样：要在两套页表里都能寻址）
```

**`userret` 在汇编里做恢复工作（同样在 `trampoline.S`）：**

```
① 切换 satp 回用户页表
   （现在在 TRAMPOLINE 页，切换后仍可寻址）

② 从 trapframe 里把全部 32 个寄存器恢复回去

③ 执行 sret 指令：
   CPU 从 sepc 读地址，切换回 U-mode，跳到用户程序
```

到这里，用户程序从它的视角来看，什么都没有发生——它的所有寄存器和它离开时完全一样，PC 回到了 `ecall` 的下一条指令（因为 `usertrap()` 在处理系统调用时对 `epc` 加了 4）。

把这条完整的路画出来：

```
用户程序 (U-mode)
  │
  │  ecall
  │  ─────────────────────────── CPU 硬件自动完成 ──────────
  │  切换到 S-mode
  │  sepc ← 当前 PC（ecall 地址）
  │  跳到 stvec（= TRAMPOLINE + uservec 偏移）
  ▼
uservec (trampoline.S, S-mode)
  │  csrrw 换出 a0 → 拿到 trapframe 地址
  │  保存 32 个通用寄存器到 trapframe
  │  sp ← trapframe->kernel_sp（切换到内核栈）
  │  satp ← trapframe->kernel_satp（切换到内核页表）
  │  跳到 trapframe->kernel_trap（= usertrap）
  ▼
usertrap() (trap.c, S-mode, 内核页表, 内核栈)
  │  stvec ← kernelvec（内核内部 trap 走内核路径）
  │  trapframe->epc ← sepc（防止被覆盖）
  │  判断 scause：
  │    == 8 → syscall()
  │    中断  → 设备处理 / 调度
  │    其他  → 异常处理
  │  调用 usertrapret()
  ▼
usertrapret() (trap.c)
  │  关中断
  │  stvec ← uservec（恢复用户路径）
  │  写入 trapframe：kernel_satp / kernel_sp / kernel_trap
  │  sstatus：SPP=0, SPIE=1
  │  sepc ← trapframe->epc（告诉 sret 跳哪里）
  │  跳到 TRAMPOLINE + userret 偏移
  ▼
userret (trampoline.S, S-mode)
  │  satp ← 用户页表（切换回用户页表）
  │  从 trapframe 恢复 32 个通用寄存器
  │  sret
  │  ─────────────────────────── CPU 硬件自动完成 ──────────
  │  切换回 U-mode
  │  PC ← sepc（ecall 的下一条指令）
  ▼
用户程序 (U-mode) 继续执行
```

这就是 trap 的完整来回路径。

------

## 九、Lab 4 的两个任务

现在基于这条完整的路径，来说明 Lab 4 的两个任务各自在哪里切入。

### 任务一：Backtrace（打印调用链）

用户程序从 `main()` 开始，可能调用了 `f()`，`f()` 里又调用了 `g()`，`g()` 里执行了某个操作出错了。我们想知道：出错时，调用路径是什么？

这个需求就是 **backtrace（调用栈回溯）**：从当前函数出发，沿着调用链一路往上，把每一层的函数返回地址打印出来。

要实现这个，需要理解函数调用时栈帧是怎么组织的。在 RISC-V 里，每次函数调用，被调用的函数会在栈上分配一个栈帧，栈帧里固定保存两个东西：当前函数的返回地址（ra），以及**上一层栈帧的起始位置**（调用者的 fp，即 frame pointer，帧指针）。

```
高地址
  ┌──────────────────────┐ ← 调用者的 fp（上一层栈帧）
  │   调用者的返回地址      │
  │   调用者的 fp         │
  │   调用者的局部变量     │
  ├──────────────────────┤ ← 当前函数的 fp（s0 寄存器）
  │   当前函数的返回地址    │  fp - 8
  │   当前函数保存的 fp    │  fp - 16（= 调用者的 fp）
  │   当前函数的局部变量    │
  └──────────────────────┘ ← sp（栈顶）
低地址
```

有了这个结构，回溯的方法就清晰了：

```
从当前 fp 出发
  → fp - 8 存的是当前函数的返回地址，打印它
  → fp - 16 存的是上一层的 fp，把它当作新的 fp
  → 重复，直到 fp 超出当前页的范围
```

每个进程的内核栈只占一页，所以 fp 一旦走到页边界之外，就说明到顶了。

任务一在这条完整路径图上的位置：**不改 trap 路径，只是利用 trap 进入内核时能访问内核栈这个机会，从内核栈上的帧指针往上爬。**

### 任务二：Alarm（定时回调用户函数）

用户程序有时候需要定期做某件事，比如每过 n 个 CPU 时钟周期，就执行一个用户提供的函数。

这件事靠用户程序自己实现做不到，因为用户程序运行时根本不知道时间过了多久——时钟中断由内核接收，用户程序看不到。

xv6 里定时器每隔固定时间产生一次中断，内核在 `usertrap()` 里处理它（`which_dev == 2` 的分支）。

任务二要实现两个新的系统调用：

- `sigalarm(n, fn)`：注册一个 alarm，意思是"每隔 n 次定时器中断，调用一次用户函数 fn"。
- `sigreturn()`：用户的 fn 执行完之后调用，用来告诉内核"fn 已经跑完了，把控制权还给被打断的用户程序"。

实现的关键在于：内核在计数到 n 次之后，不能直接跳到 fn 里去——因为此时在内核里，不能直接执行用户代码。

内核能做的是：**在返回用户空间之前，修改 trapframe->epc**，把它从"被打断的那条指令地址"改成"fn 的地址"。这样 `userret` 里执行 `sret` 之后，CPU 跳到的就是 fn，而不是原来的用户程序。

```
正常 trap 返回路径：
  trapframe->epc = 被打断时的 PC
  → sret 后用户程序从断点继续

alarm 触发时的修改：
  trapframe->epc = fn 的地址
  → sret 后 CPU 跳到 fn 执行
```

fn 执行完之后调用 `sigreturn()`，内核需要把寄存器状态恢复到被打断时的样子，让用户程序从原来的断点继续执行。这意味着需要在触发 alarm 之前，把当时完整的 trapframe 另存一份，等 `sigreturn()` 调用时再恢复。

任务二在路径图上的位置：**在 `usertrap()` 处理定时器中断的分支里，修改 trapframe->epc，拦截返回路径，把用户程序的控制权临时转交给 fn。**

------

## 十、两个任务的关联

两个任务并不是彼此孤立的练习，它们都在同一套理解框架里：

```
任务一（backtrace）：
  trap 进入内核 → 内核栈上有完整的调用链信息 → 从 fp 往上爬

任务二（alarm）：
  trap 进入内核 → 处理定时器中断 → 修改 epc → 返回时跳到用户函数
                                              → 用户函数执行完 → sigreturn → 恢复状态
```

共同点是：两个任务都在**利用 trap 的结构做事**，而不是在 trap 路径之外另起炉灶。

------

## 十一、切换到 traps 分支

好的，只保留成功且必要的步骤，去掉失误操作（stash/pop、配置 git 身份等）。以下是你在超级页任务完成后，切换到下一个实验所输入的核心指令及其作用：

- `git add .`  
  将当前目录下所有修改（包括新增、删除的文件）添加到暂存区，准备提交。

- `git commit -m "完成任务四：超级页功能"`  
  将暂存区的修改提交到本地仓库，生成一条提交记录，便于版本管理。

- `git status`  
  查看当前工作区和暂存区状态，确认是否干净、当前分支是否正确。

- `git branch -a`  
  列出所有本地分支和远程分支，用于确认可切换的目标分支名（如 `traps`）。

- `git switch traps`  
  切换到 `traps` 分支（如果本地不存在，则基于远程同名分支自动创建并切换），开始下一个实验（Lab 4: Traps）。

------

到这里，Lab 4 的整体结构就清楚了：一套完整的 trap 来回路径，加上两个分别从"进入"侧和"返回"侧切入的任务。接下来我们分任务逐个深入。