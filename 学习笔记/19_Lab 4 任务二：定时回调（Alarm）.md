------

# 19_Lab 4 任务二：定时回调（Alarm）

------

## 【章节导读】

好，完整重写章节导读。

------

## 【章节导读】

**我们已经知道什么：**

在第16讲里，我们把 trap 的来回路径完整追踪了一遍。这里先把那条路径重新过一下，因为 alarm 任务的全部设计都建立在它上面。

用户程序执行 `ecall` 时，CPU 硬件自动完成三件事：切换到 S-mode，把当前 PC 存进 `sepc` 寄存器，把 PC 跳到 `stvec` 存的地址。`stvec` 指向 trampoline 页里的 `uservec`，`uservec` 把用户程序的 32 个通用寄存器全部保存到 `trapframe`，切换到内核栈和内核页表，然后跳进 `usertrap()`。

`usertrap()` 进来做的第一件事是：

```c
p->trapframe->epc = r_sepc();
```

把 `sepc` 里的值读出来，存进 `trapframe->epc`。为什么要转存一次？因为 `sepc` 只有一个，如果处理过程中再次发生中断，`sepc` 就会被覆盖，原来的用户 PC 就丢了。转存到 `trapframe->epc` 这个内存字段里，就不会被覆盖。

处理完之后，`usertrap()` 调用 `usertrapret()`。`usertrapret()` 在返回用户空间之前，会做这一步：

```c
w_sepc(p->trapframe->epc);
```

把 `trapframe->epc` 的值写入 `sepc` 寄存器。随后跳进 trampoline 页里的 `userret`，`userret` 把 32 个寄存器从 trapframe 里恢复回去，执行 `sret`。`sret` 的行为是：把 PC 改成 `sepc` 里的值，同时把权限切回 U-mode。

所以这条链走完之后，用户程序从被打断的那条指令继续执行：

```
usertrap()
  │  trapframe->epc ← sepc（被打断时的用户 PC）
  │
  ▼
usertrapret()
  │  sepc ← trapframe->epc
  │
  ▼
userret → sret
  │  PC ← sepc
  ▼
用户程序从断点继续
```

这条链有一个关键性质：**`trapframe->epc` 是唯一决定用户程序"回到哪里"的数据**。只要我们在 `usertrapret()` 运行之前把它改成别的地址，`sret` 之后 CPU 就会跳到那个地址去，而不是原来的断点：

```
usertrap()
  │  trapframe->epc ← sepc（被打断时的用户 PC）
  │
  │  ← 在这里把 trapframe->epc 改成 fn 的地址
  │
  ▼
usertrapret()
  │  sepc ← trapframe->epc（= fn 的地址）
  │
  ▼
userret → sret
  │  PC ← sepc（= fn 的地址）
  ▼
用户空间：CPU 跳到 fn 执行
```

在第16讲里，我们还看到了 `usertrap()` 里处理定时器中断的那个分支：

```c
if(which_dev == 2)
    yield();
```

每次定时器触发一次中断，`which_dev` 就被 `devintr()` 设为 2，走进这个分支。alarm 任务要实现的效果是：每隔 n 次定时器中断，把 `trapframe->epc` 改成 fn 的地址——这个改动就发生在这个分支里，在 `yield()` 和 `usertrapret()` 之前。

在第08讲和第09讲里，我们已经完整做过两次系统调用的添加：`user/user.h` 里加声明、`user/usys.pl` 里加 `entry`、`kernel/syscall.h` 里分配编号、`kernel/syscall.c` 里加 `extern` 声明和函数指针表项、`kernel/sysproc.c` 里写实现函数。这套流程已经熟悉了。在第09讲的 trace 任务里，我们还学过了给 `struct proc` 添加新字段的做法。

**我们还不知道的：**

有两个问题是从已知内容里自然生长出来的，但答案还没有推导过。

第一个问题从这里出发：我们已经知道，alarm 触发时要把 `trapframe->epc` 改成 fn 的地址，这样 `sret` 之后 CPU 就跳到 fn 去执行。fn 是用户空间里的一个函数，它跑完之后，怎么让内核知道"fn 跑完了，请把原来的用户程序恢复执行"？

用户代码没有办法直接修改内核里的数据，用户代码和内核之间唯一的通道就是系统调用。所以 fn 跑完之后，必须再调用一个新的系统调用来告诉内核。

但这个系统调用要做什么？它要把被打断时的用户程序状态恢复回去——首先是 `trapframe->epc`，要改回原来那条指令的地址。但我们在触发 alarm 时，已经把 `trapframe->epc` 覆盖成 fn 的地址了，原来的值早就不见了。

不只是 epc。**fn 是一个正常的用户函数，**它在用户空间运行时会按照 RISC-V 调用规约使用各种通用寄存器。我们在第16讲里见过 trapframe 保存了用户程序的 32 个通用寄存器——fn 运行期间修改了哪些寄存器，那些寄存器在 trapframe 里的值就已经被污染了。等 fn 跑完再去恢复，拿到的已经是 fn 的状态，不是被打断时用户程序的状态。

所以问题归结为：**触发 alarm、改掉 `trapframe->epc` 之前，必须先把当时整个 trapframe 的内容另存一份。**等那个新系统调用被调用时，用保存的副本把 trapframe 全部还原，`sret` 之后用户程序看到的就是被打断那一刻的状态，好像什么都没发生过。副本存在哪里、怎么还原，这是第一个要推导的问题。

第二个问题从这里出发：fn 是用户函数，它在用户空间执行，执行期间 CPU 仍然会收到定时器中断，`usertrap()` 仍然会被调用，计数器仍然在累加。如果 fn 还没跑完，计数器又到了 n 次，我们的触发逻辑就会再次执行——再次改掉 `trapframe->epc`，还会再次覆盖那份保存下来的副本。但副本里存的是触发第一次 alarm 时被打断的原始用户程序状态，一旦被覆盖，这份状态就永久丢失了，原来的用户程序再也没有办法恢复。这种情况怎么防止，是第二个要推导的问题。

**讲解思路：**

我们在"我们还不知道的"里识别出了两个问题，但在解决它们之前，还有一个更基础的前提没有处理：内核现在完全不知道用户程序想要注册 alarm，更不知道 n 是多少、fn 的地址是什么。所以我们先从这里出发——用户程序怎么把这两个信息传给内核，内核收到之后存在哪里。

这个问题在第08讲里我们处理过类似的情形：用户程序想把一个整数传给内核，走的是系统调用这条路，内核把它存进 `struct proc` 的某个字段里。顺着这个已经熟悉的模式，我们就能推出这里需要做什么。

把这个前提处理完之后，内核就有了 n 和 fn 的地址。接下来才能回头解决两个问题里的第一个——触发时怎么同时把 trapframe 保存下来，fn 跑完后怎么用保存的内容还原回去。

两个问题都解决之后，最后再处理"fn 还在执行、alarm 却又触发了"的情况，看清楚不加防护时会出什么问题，再推导出防护要怎么写。

**学完之后我们能做到的：**

能完整实现两个新系统调用，通过 `alarmtest` 的全部测试，并说清楚每一行代码的来源和必要性。



## 零、整体实现思路

alarm 机制要让内核在每隔 n 次定时器中断后，把控制权临时交给用户提供的函数 fn，fn 跑完之后再把控制权还给被打断的用户程序。要实现这件事，整体上需要在四个地方做改动，它们各自负责一件事，缺任何一个机制都不能完整运转。

**第一件：让进程能记住 n 和 fn。** 内核靠 `struct proc` 管理每个进程的私有数据。现在需要给它新加几个字段：间隔 n、fn 的地址、当前已经过了几次 tick 的计数器，以及后面会用到的 trapframe 副本和重入标志位。

**第二件：提供一个系统调用让用户程序把 n 和 fn 告诉内核。** 这就是 `sigalarm`，它做的事情只有一件：把用户传来的 n 和 fn 写进当前进程的 `struct proc` 字段里。这套做法在第08讲里已经走过两遍了。

**第三件：在每次定时器中断里计数，计满就触发。** 触发的位置在 `usertrap()` 的 `which_dev == 2` 分支里。触发时做两件事：一是把当前 trapframe 整体复制一份保存起来（这是还原的依据）；二是把 `trapframe->epc` 改成 fn 的地址，让 `sret` 之后 CPU 跳到 fn 去执行。

**第四件：提供一个系统调用让 fn 告诉内核"我跑完了"。** 这就是 `sigreturn`，它把保存的 trapframe 副本整体还原回去，`sret` 之后用户程序就从被打断的原始断点继续执行。

这四件事的配合关系如下：

```
用户程序调用 sigalarm(n, fn)
    │
    ▼
sys_sigalarm：n、fn 存入 struct proc
    │
    ▼
用户程序继续运行，每次定时器中断进入 usertrap()
    │  计数器 +1
    │  计数器 == n？
    │       │ 是
    │       ▼
    │  保存完整 trapframe 副本
    │  trapframe->epc ← fn 地址
    │       │
    │       ▼
    │  sret → CPU 跳到 fn
    │       │
    │       ▼
    │  fn 在用户空间执行
    │       │
    │       ▼
    │  fn 调用 sigreturn()
    │       │
    │       ▼
    │  sys_sigreturn：用副本还原整个 trapframe
    │       │
    │       ▼
    │  sret → CPU 回到原始断点
    ▼
用户程序从被打断处继续，毫不知情
```

------

## 一、问题的出发点：用户程序怎么让内核知道它想注册一个 alarm

我们先想清楚一件事：用户程序想让内核每隔 n 个 tick 调用一次函数 fn，但内核根本不主动问用户程序"你有没有需要我定期做的事"。用户程序必须主动告诉内核这件事，而用户程序和内核之间唯一的沟通通道就是系统调用。

所以任务二的第一步，是设计一个系统调用让用户程序把 n 和 fn 传给内核。这就是 `sigalarm(n, fn)`：

```
用户程序：sigalarm(5, my_handler);
          意思是：每隔 5 次定时器中断，调用一次 my_handler
```

收到这个调用之后，内核需要把 n 和 fn 记录下来——记在哪里？记在这个进程自己的 `struct proc` 里。因为每个进程的 alarm 设置是独立的，不能放在全局变量里。

从第09讲 trace 的模式来推：给进程加私有数据，就在 `proc.h` 里的 `struct proc` 末尾加字段。

我们需要记住什么：

- `n`：间隔，几次中断触发一次（整数）
- `fn`：用户函数的地址（64 位地址值）

所以在 `struct proc` 里加两个字段：

```c
int alarm_interval;    // 每隔多少次 tick 触发一次，0 表示不触发
uint64 alarm_handler;  // 用户提供的函数地址
```

这两个字段由 `sys_sigalarm` 写入，由 `usertrap()` 里的定时器分支读取。

------

## 二、实现 sys_sigalarm：把 n 和 fn 存进 proc

有了字段，就可以写 `sys_sigalarm` 了。用户调用 `sigalarm(n, fn)` 时，n 是第 0 个参数（整数），fn 是第 1 个参数（函数指针，本质是一个 64 位地址值）。

回顾第08讲：整数参数用 `argint` 读取；在第09讲 `sysinfo` 里，指针参数用 `argaddr` 读取（因为地址是 64 位的，`argint` 只能处理 32 位整数会截断）。fn 是一个地址，所以要用 `argaddr`。

```c
uint64
sys_sigalarm(void)
{
  struct proc *p = myproc();
  int n;
  uint64 fn;

  argint(0, &n);
  argaddr(1, &fn);

  p->alarm_interval = n;
  p->alarm_handler  = fn;

  return 0;
}
```

这个函数放在 `kernel/sysproc.c` 的末尾，紧接 `sys_uptime` 之后。

------

## 三、在 usertrap() 里计数：每次定时器中断加一，满 n 次触发

`sys_sigalarm` 把 n 和 fn 存好了。接下来，内核怎么知道"已经过了多少次定时器中断"？

需要再给每个进程加一个计数器，记录自上次触发 alarm 之后经过了几次 tick：

```c
int alarm_ticks;   // 自上次触发以来已经过了几次 tick
```

每次定时器中断进入 `usertrap()` 时，`which_dev` 会被 `devintr()` 赋值为 2。

我们在第16讲里看过 `usertrap()` 的完整源码，里面有这样一段：

```c
} else if((which_dev = devintr()) != 0){
    // ok
}
...
if(which_dev == 2)
    yield();
```

`which_dev` 是 `usertrap()` 里声明的一个局部整数变量，初始为 0。

`devintr()` 是判断当前 trap 是否来自某个硬件设备中断的函数——

- 如果是定时器中断，它返回 2；如果是其他设备中断，返回 1；
-  如果不是任何已知设备，返回 0。这个返回值被直接赋给了 `which_dev`。

所以每次定时器产生中断，`which_dev` 就变成 2，走进下面那个 `if(which_dev == 2)` 分支。我们要加的计数逻辑，就在这个分支里展开。

计数的逻辑要加在这里。每次 `which_dev == 2`，就把 `alarm_ticks` 加一；一旦 `alarm_ticks` 达到 `alarm_interval`，就触发 alarm。

触发的方式，我们在第16讲里已经推导过：把 `trapframe->epc` 改成 `fn` 的地址。`usertrapret()` 之后执行 `sret`，CPU 就跳到 fn 去执行，而不是回到被打断的原始用户程序。

但在改 `trapframe->epc` 之前，必须先把被打断那一刻的 `trapframe->epc`（也就是原始用户程序的断点）保存下来——否则 fn 跑完之后就再也找不回来了。

------

## 四、保存整个 trapframe，而不只是 epc

这里有一个容易踩的坑：需要保存的不只是 `epc`，而是整个 `trapframe`。

原因是：fn 是一个用户函数，它在用户空间里运行，会按照 RISC-V 调用规约使用 `a0`、`a1`、`t0`……等各种寄存器。等 fn 执行完调用 `sigreturn()`，`sigreturn()` 需要把被打断时的所有寄存器全部恢复原样，用户程序才能从断点继续运行，就好像什么都没发生过一样。

如果只保存了 `epc`，恢复时其他寄存器的值已经被 fn 改过了，用户程序恢复执行后拿到的是被污染的寄存器，行为就是未定义的。

所以需要保存一份完整的 `trapframe` 副本。最直接的做法是在 `struct proc` 里嵌入一个 `struct trapframe` 类型的字段：

```c
struct trapframe alarm_frame;   // 触发 alarm 时保存的完整用户寄存器状态
```

`struct trapframe` 的大小是 288 字节（我们在第16讲的 `proc.h` 里看到过它的完整字段列表），嵌入进 `struct proc` 里不需要额外的内存分配，也不需要在 `allocproc`/`freeproc` 里做特殊处理。

------

## 五、加上计数和触发逻辑

现在可以把完整的触发逻辑写进 `usertrap()` 里了。把现有的：

```c
if(which_dev == 2)
    yield();
```

改成：

```c
if(which_dev == 2) {
    if(p->alarm_interval > 0) {
        p->alarm_ticks++;
        if(p->alarm_ticks >= p->alarm_interval) {
            p->alarm_ticks = 0;
            p->alarm_frame = *p->trapframe;        // 保存完整的当前寄存器状态
            p->trapframe->epc = p->alarm_handler;  // 重定向：fn 的地址
        }
    }
    yield();
}
```

逐行说明：

`if(p->alarm_interval > 0)` — 只有用户程序注册了 alarm（interval 不为 0）才计数，否则什么都不做，保持原有行为。

`p->alarm_ticks++` — 每次定时器中断给当前进程的计数器加一。

`if(p->alarm_ticks >= p->alarm_interval)` — 达到了目标次数。

`p->alarm_ticks = 0` — 计数器归零，为下一轮计数做准备。

`p->alarm_frame = *p->trapframe` — 把当前 trapframe 整体复制一份到 alarm_frame。`*p->trapframe` 是解引用，得到结构体本身的值；赋给 `p->alarm_frame`（也是结构体，不是指针），C 的结构体赋值会把所有字段复制过去。

`p->trapframe->epc = p->alarm_handler` — 把原来的用户断点地址（被打断时的 PC）替换成 fn 的地址。`usertrapret()` 里会把 `trapframe->epc` 写入 `sepc`，`sret` 之后 CPU 跳到的就是 fn。

这段逻辑紧接在 `killed(p)` 检查之后、`yield()` 之前插入。完整的上下文是：

```c
  if(killed(p))
    exit(-1);

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2) {
    if(p->alarm_interval > 0) {
      p->alarm_ticks++;
      if(p->alarm_ticks >= p->alarm_interval) {
        p->alarm_ticks = 0;
        p->alarm_frame = *p->trapframe;
        p->trapframe->epc = p->alarm_handler;
      }
    }
    yield();
  }

  usertrapret();
```

位置不能放错：必须在 `usertrapret()` 之前——因为 `usertrapret()` 会把 `trapframe->epc` 写入 `sepc`，我们必须在它运行之前改好 `epc`，否则改动对这次返回不生效。

------

## 六、实现 sys_sigreturn：把原始状态还给用户程序

fn 在用户空间执行完之后，它的最后一步是调用 `sigreturn()`。这个系统调用的工作是：把我们之前保存的 `alarm_frame` 恢复回 `trapframe`，让这次 `usertrapret()` 返回时，用户程序看到的寄存器状态是被打断那一刻的状态，而不是 fn 执行完时的状态。

```c
uint64
sys_sigreturn(void)
{
  // 取出当前进程的 struct proc 指针，
  // 后续对 trapframe 和 alarm_frame 的操作都通过它访问
  struct proc *p = myproc();

  // 用触发 alarm 时保存的副本整体覆盖当前 trapframe，
  // 把 epc 和全部 32 个通用寄存器都还原回被打断那一刻的状态
  *p->trapframe = p->alarm_frame;

  // 还原后 trapframe->a0 已经是原始用户程序的 a0 值。
  // syscall() 会把 sys_sigreturn 的返回值写入 trapframe->a0，
  // 如果这里返回 0，a0 就被覆盖成 0，原始值就丢了。
  // 返回 trapframe->a0 本身，等于让 syscall() 写回同一个值，a0 不受影响。
  return p->trapframe->a0;
}
```

这里有一个不直觉的地方：为什么返回的是 `p->trapframe->a0`，而不是 0？

我们在第08讲里知道：`sys_xxx` 函数的返回值会被存进 `p->trapframe->a0`，这就是用户程序拿到的系统调用返回值。

但 `sys_sigreturn` 的执行会发生这样一个序列：

```
sys_sigreturn 执行
  │
  ├─ *p->trapframe = p->alarm_frame;   ← 恢复了整个 trapframe，包括 a0
  │
  └─ return p->trapframe->a0;
        │
        ▼
  syscall() 里：p->trapframe->a0 = syscalls[num]();
                                 ↑
        把 sys_sigreturn 的返回值写入 trapframe->a0
```

问题在于：恢复 trapframe 之后，`trapframe->a0` 已经是被打断时的原始值了。但 `syscall()` 会用 `sys_sigreturn` 的返回值覆盖 `trapframe->a0`——如果 `sys_sigreturn` 返回 0，`trapframe->a0` 就被写成 0，原始值就丢了。

解决方法是：让 `sys_sigreturn` 返回已经恢复好的 `trapframe->a0`，这样 `syscall()` 把这个值写回去，等于没有改变——原始 `a0` 得以保留。

------

## 七、重入问题：fn 还没跑完，下一次 alarm 又触发了

到目前为止，机制已经可以跑起来了。但还有一个没处理的情况。

设想：n=5，fn 是一个开销较大的用户函数，它在执行过程中 CPU 还会多次接收定时器中断（每次 `usertrap()` 都会被调用）。一旦又计数满 5 次，我们的代码就会再次把 `trapframe->epc` 改成 fn 的地址、再次覆盖 `alarm_frame`——而此时 fn 还没跑完，`alarm_frame` 里存的是原始用户程序的状态，一旦被覆盖，原始状态就再也找不回来了。

用时序图来看这个问题：

```
原始用户程序运行
    │
    │  定时器中断（第5次）
    ▼
usertrap()
    │  alarm 触发：保存 alarm_frame，epc → fn
    ▼
fn 开始在用户空间执行
    │
    │  定时器中断（在 fn 执行期间，又计了5次）
    ▼
usertrap()
    │  alarm 又触发：alarm_frame 被覆盖！（原始状态丢失）
    │  epc → fn（fn 被重入调用）
    ▼
sigreturn 永远无法正确恢复原始用户程序
```

解决方法：加一个标志位，记录"fn 是否正在运行"。如果 fn 已经在运行，就不允许再次触发 alarm，直到 `sigreturn` 被调用、fn 跑完为止。

在 `struct proc` 里加：

```c
int alarm_on;   // 1 表示 fn 正在运行，此时不允许再触发 alarm；0 表示可以触发
```

触发时设为 1，`sigreturn` 里清回 0。usertrap 里的触发条件加上检查：

```c
if(p->alarm_ticks >= p->alarm_interval && !p->alarm_on) {
    p->alarm_ticks = 0;
    p->alarm_on = 1;                               // 标记：fn 正在运行
    p->alarm_frame = *p->trapframe;
    p->trapframe->epc = p->alarm_handler;
}
```

`sys_sigreturn` 里在恢复 trapframe 之后加一行：

```c
uint64
sys_sigreturn(void)
{
  struct proc *p = myproc();
  *p->trapframe = p->alarm_frame;
  p->alarm_on = 0;                   // fn 已结束，允许下次触发
  return p->trapframe->a0;
}
```

------

## 八、所有改动汇总

### 改动一：kernel/proc.h

在 `struct proc` 的末尾（`char name[16]` 之后）加四个字段：

```c
  int alarm_interval;         // 每隔多少次 tick 触发一次，0 表示不触发
  uint64 alarm_handler;       // 用户提供的函数地址
  int alarm_ticks;            // 自上次触发以来已经过了几次 tick
  int alarm_on;               // 1: fn 正在运行，禁止重入；0: 可以触发
  struct trapframe alarm_frame; // 触发时保存的完整寄存器状态
```

我们给 `struct proc` 新加了四个字段。现在要想一个问题：每次创建新进程时，这四个字段的初始值是什么？

如果不主动赋值，它们的内容是不确定的——进程复用的是内存池里回收回来的旧 `struct proc`，里面可能残留着上一个进程留下的数据。`alarm_interval` 如果残留了一个非零值，新进程一上来就会被当作注册过 alarm，这显然是错的。

如何给这些刚创建的结构体初始化？

`allocproc` 的作用是从固定的全局进程表 `proc[]` 中分配一个空闲进程控制块。

它先**遍历所有进程槽位**，对每个槽位加锁后检查状态是否为 `UNUSED`。一旦找到空闲槽位，就**用 `goto found` 跳出循环，并在标签处开始初始化**：分配 pid、标记为 `USED`、分配陷阱帧页、创建用户页表、设置内核上下文（`ra=forkret`，`sp=内核栈顶`）。

注意此时**依然持有该进程的锁**，返回后由调用者继续完成并最终释放锁。如果遍历完整个表都没找到 `UNUSED` 状态，就返回 0。

之所以会没有空闲槽位，是因为进程表大小固定（通常 64），当**同时运行的进程数达到上限**，或**大量僵尸进程未被父进程 `wait` 回收**，或内核进程未正确释放时，所有槽位都被占用，导致新进程无法创建。

所以必须在进程创建时把这四个字段显式清零。进程创建走的是 `allocproc` 函数（proc.c），我们在第12讲里已经在这里加过初始化代码。打开 `allocproc`，找到 `p->state = USED;` 这一行，在它之后、`if((p->trapframe = ...) == 0)` 这一行之前，加：

```c
p->alarm_interval = 0;
p->alarm_handler  = 0;
p->alarm_ticks    = 0;
p->alarm_on       = 0;
```

放在这个位置的原因：`p->state = USED` 刚执行完，说明这个进程槽已经被占用、开始初始化，但 trapframe 还没有分配。我们在 trapframe 分配之前把自己的字段清零，顺序上是安全的，也和 xv6 里其他字段的初始化位置保持一致。

------

### 改动二：kernel/trap.c

把 `usertrap()` 里的：

```c
  if(which_dev == 2)
    yield();
```

改为：

```c
  if(which_dev == 2) {
    if(p->alarm_interval > 0) {
      p->alarm_ticks++;
      if(p->alarm_ticks >= p->alarm_interval && !p->alarm_on) {
        p->alarm_ticks = 0;
        p->alarm_on = 1;
        p->alarm_frame = *p->trapframe;
        p->trapframe->epc = p->alarm_handler;
      }
    }
    yield();
  }
```

------

### 改动三：kernel/sysproc.c

在文件末尾（`sys_uptime` 之后）追加两个函数：

```c
uint64
sys_sigalarm(void)
{
  struct proc *p = myproc();
  int n;
  uint64 fn;

  argint(0, &n);
  argaddr(1, &fn);

  p->alarm_interval = n;
  p->alarm_handler  = fn;

  return 0;
}

uint64
sys_sigreturn(void)
{
  struct proc *p = myproc();
  *p->trapframe = p->alarm_frame;
  p->alarm_on = 0;
  return p->trapframe->a0;
}
```

------

### 改动四：kernel/syscall.h

在文件末尾（`#define SYS_close 21` 之后）加两行。具体编号取决于你的 `syscall.h` 当前的最大编号：如果 trace（22）和 sysinfo（23）已经在文件里了，就从 24 开始；如果还没有，就从 22 开始。这里以还没有为例，加：

```c
#define SYS_sigalarm  22
#define SYS_sigreturn 23
```

------

### 改动五：kernel/syscall.c

在已有的 `extern` 声明列表末尾加两行：

```c
extern uint64 sys_sigalarm(void);
extern uint64 sys_sigreturn(void);
```

在函数指针表末尾（`[SYS_close] sys_close,` 之后）加两行：

```c
[SYS_sigalarm]  sys_sigalarm,
[SYS_sigreturn] sys_sigreturn,
```

这两处都必须在 `syscall()` 函数定义的前面，原因和第08讲说过的一样：C 要求变量和声明出现在使用之前。

------

### 改动六：user/user.h

在已有的系统调用声明列表末尾加两行：

```c
int sigalarm(int ticks, void (*handler)());
int sigreturn(void);
```

`void (*handler)()` 是函数指针类型，表示"指向一个没有参数、没有返回值的函数的指针"，这和 `alarmtest.c` 里调用 `sigalarm` 时传入的 handler 类型一致。

------

### 改动七：user/usys.pl

在文件末尾加两行：

```pl
entry("sigalarm");
entry("sigreturn");
```

------

打开 `Makefile`，找到 `UPROGS` 列表，加一行：

```
$U/_alarmtest\
```



## 九、整条路径串起来

实现完成之后，`alarmtest` 运行时经历的完整过程如下：

```
alarmtest 在用户空间执行
    │
    │  调用 sigalarm(2, periodic)
    │  （2 次 tick 后调用 periodic 函数）
    ▼
sys_sigalarm 执行
    │  p->alarm_interval = 2
    │  p->alarm_handler = periodic 的地址
    ▼
alarmtest 继续在用户空间执行
    │
    │  第1次定时器中断
    ▼
usertrap()：which_dev = 2
    │  alarm_ticks++ → alarm_ticks = 1，未满，不触发
    │  yield()
    ▼
alarmtest 继续
    │
    │  第2次定时器中断
    ▼
usertrap()：which_dev = 2
    │  alarm_ticks++ → alarm_ticks = 2，满足条件
    │  alarm_ticks = 0，alarm_on = 1
    │  alarm_frame ← 当前 trapframe 的完整副本
    │  trapframe->epc ← periodic 的地址
    │  yield()
    ▼
usertrapret() → sret
    │  sepc = trapframe->epc = periodic 的地址
    ▼
用户空间：CPU 跳到 periodic 执行
    │
    │  periodic 跑完，调用 sigreturn()
    ▼
sys_sigreturn 执行
    │  *p->trapframe = p->alarm_frame  ← 恢复所有寄存器
    │  p->alarm_on = 0                 ← 允许下次触发
    │  return p->trapframe->a0         ← a0 的值等于恢复前的原始值
    ▼
usertrapret() → sret
    │  sepc = trapframe->epc = 被打断时 alarmtest 的原始 PC
    ▼
alarmtest 从断点继续执行，毫不知情
```

------

## 十、测试

编译并启动 xv6：

```bash
make qemu
```

在 xv6 shell 里运行：

```bash
$ alarmtest
```

正常通过时会看到类似：

```
test0 start
......alarm!
test0 passed
test1 start
...alarm!
...alarm!
...alarm!
test1 passed
test2 start
...alarm!
...alarm!
test2 passed
test3 start
test3 passed
```

如果看到 `test0 passed` 但 `test1` 卡住或出错，通常是 `sigreturn` 里的寄存器恢复不完整，或者 `alarm_on` 没有正确实现，导致 fn 跑完之后用户程序回不到正确的地方。

在 Linux 终端里用 grading 脚本验证：

```bash
./grade-lab-traps alarmtest
```

看到各项 `OK` 代表通过。