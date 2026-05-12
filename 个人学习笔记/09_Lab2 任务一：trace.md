------

# 09_Lab2 任务一：trace

------

## 【章节导读】

**你已经知道什么：** 你在概览里已经搞清楚了一件事：添加一个新系统调用，需要在五个固定的地方按固定格式填写内容。你还知道了这五个地方的作用和格式，以及 `argint` 是怎么从寄存器里取参数的。

![0](assets/0.svg)

![2](assets/2.svg)

**这一章要解决什么问题：** `trace` 不是一个普通的系统调用，它有一个其他系统调用没有的特殊要求——它需要"持续生效"。你调用 `trace(32)` 之后，后续这个进程每次调用任何系统调用，内核都要检查一下要不要打印。

**这意味着内核必须在某个地方"记住"这个进程打开了追踪、追踪的是哪些系统调用**。记在哪里？怎么记？这是这个任务的核心问题。

**讲解思路：** 先从"内核需要记住 mask"这个需求，推导出要修改 `proc.h` 里的进程结构体。再从"每次系统调用结束后需要检查"，推导出要修改 `syscall.c` 里的调度函数。其余五个地方按固定模板填写。最后讲 `trace.c` 这个用户程序怎么写。

**学完之后你能做什么：** 完整实现 `trace`，理解"内核如何给每个进程单独记录状态"这个模式——这个模式在后续所有 Lab 里都会反复出现。

**trace用法：**

```
trace <mask> <command> [args...]

trace 32 grep hello README
│    │   │    │     │
│    │   │    │     └── 命令参数（文件名）
│    │   │    └── 命令参数（搜索字符串）
│    │   └── 要执行的命令
│    └── 掩码：追踪 read 系统调用（1<<5 = 32）
└── 追踪命令本身
```

| 参数        | 含义                                                         |
| ----------- | ------------------------------------------------------------ |
| `mask`      | 追踪掩码，用位图表示要追踪哪些系统调用。第 n 位为 1 表示追踪编号为 n 的系统调用。例如：32 = 1<<5，表示追踪 read（编号5） |
| `command`   | 要执行的命令名称                                             |
| `[args...]` | 该命令的参数（可选）                                         |

------

## 一、背景知识

### 1. 内核怎么"记住"某个进程的状态

`trace` 和你在 Lab 1 里写的所有系统调用有一个根本的不同。

`sleep(n)` 调用一次，内核暂停 n 个 tick，调用结束，事情就完了。内核不需要在这次调用之后记住任何东西。

但 `trace(mask)` 调用一次之后，它的效果需要一直持续下去。你调用 `trace(32)` 之后，后续这个进程每次调用任何系统调用，内核都要知道"这个进程开着追踪，mask 是 32"，然后决定要不要打印。

这就带来一个问题：**内核在哪里存这个 mask？**

你首先想到的可能是：用一个全局变量存。但这行不通。xv6 里同时可以有多个进程在运行，每个进程有自己的 mask，进程 A 追踪 `read`，进程 B 追踪 `fork`，如果用一个全局变量，两个进程就会互相覆盖。

所以需要一个"每个进程各自独立拥有"的存储位置。

那我们可以自然而然地想到每个进程肯定有对应地结构体去管理，我们可以考虑在对应进程地结构体上加一个成员

你在导读 `proc.h` 时看到过 `struct proc` 这个结构体。xv6 里每个进程对应一个 `struct proc`，内核用它来记录这个进程的所有私有信息：进程 ID、进程名字、内存大小、打开的文件列表……每个进程有自己独立的 `struct proc`，一个进程的数据和另一个进程完全隔开。

这正是你需要的。`tracemask` 属于"每个进程自己的私有信息"，和 `pid`、`name` 的性质完全一样。所以存放它的位置就是：**在 `struct proc` 里加一个新字段**。

```c
struct proc {
  int pid;
  char name[16];
  // ... 其他原有字段 ...
  int tracemask;    // 新加：这个进程的追踪掩码，0 表示不追踪
};
```

加了这个字段之后，内核任何地方只要拿到某个进程的 `struct proc` 指针，就能读出或修改它的 `tracemask`。`myproc()` 函数返回的是当前正在运行的进程的 `struct proc` 指针，所以 `sys_trace()` 里写：

```c
myproc()->tracemask = mask;
```

就把 mask 存进了当前进程的结构体，后续每次系统调用时内核都能读到它。

**这是 xv6 里给进程添加私有状态的标准模式。** 以后任何时候你需要给某个进程记录一个值，第一个念头就应该是：去 `proc.h` 里的 `struct proc` 加字段。

------

### 2. 内核在哪里检查 mask 并打印

你已经知道 `kernel/syscall.c` 里有一个 `syscall()` 函数，它是所有系统调用的统一入口。打开这个文件，找到 `syscall()` 函数，它原本长这样：

```c
void
syscall(void)
{
  int num;
  struct proc *p = myproc();

  num = p->trapframe->a7;                          // 从寄存器 a7 取出系统调用编号
  if(num > 0 && num < NELEM(syscalls) && syscalls[num]) {
    p->trapframe->a0 = syscalls[num]();            // 按编号找到处理函数，调用它，存返回值
  } else {
    printf("%d %s: unknown sys call %d\n",
            p->pid, p->name, num);
    p->trapframe->a0 = -1;
  }
}
```

逐行看清楚每一行在做什么：

`num = p->trapframe->a7` 

- 从当前进程的 trapframe 里读出寄存器 `a7` 的值。这个值就是系统调用编号，是用户程序调用 `ecall` 之前用 `li a7, SYS_xxx` 放进去的。

`if(num > 0 && num < NELEM(syscalls) && syscalls[num])` 做三个检查：

- 编号大于 0
- 编号没有越界
- 这个编号在函数表里有对应的函数。

`p->trapframe->a0 = syscalls[num]()` 用编号做下标查函数指针表，取出对应的处理函数，调用它，把返回值存进寄存器 `a0`（用户程序读返回值就是从 `a0` 读的）。

else 里处理编号无效的情况，打印错误信息，返回 -1。

**每一次系统调用，不管是 `read`、`write` 还是 `fork`，都必须经过这个函数。** 

**这里是检查 mask 并打印的最佳位置：**在 `syscalls[num]()` 执行完、返回值已经存好之后，加一个检查——如果这个进程的 `tracemask` 的第 `num` 位是 1，就打印一行。

这样不需要改每一个 `sys_xxx` 函数，只需要在这一个地方加几行代码，就能覆盖所有系统调用。修改之后 `syscall()` 变成这样：

```c
void
syscall(void)
{
  int num;
  struct proc *p = myproc();

  num = p->trapframe->a7;
  if(num > 0 && num < NELEM(syscalls) && syscalls[num]) {
    p->trapframe->a0 = syscalls[num]();

    // 新增：系统调用执行完之后，检查是否需要打印追踪信息
    if(p->tracemask & (1 << num)){
      printf("%d: syscall %s -> %ld\n",
             p->pid, syscall_names[num], p->trapframe->a0);
    }

  } else {
    printf("%d %s: unknown sys call %d\n",
            p->pid, p->name, num);
    p->trapframe->a0 = -1;
  }
}
```

新加的三行放在 `p->trapframe->a0 = syscalls[num]();` 的正下方，在 if 块里面，else 之前。位置不能放错——必须在处理函数执行完、返回值已经存好之后，才能打印返回值；同时必须在 if 块里面，保证编号有效才去查名字数组，否则 `syscall_names[num]` 会越界。

`syscall_names` 是你需要新加的一个字符串数组，下标是编号，值是系统调用名字，专门用来把编号翻译成可读的名字。它的定义和函数指针表的格式完全一样，必须放在 `syscall()` 函数定义的**前面**，否则编译报错 `undeclared`。

------

### 3. 打印时需要知道系统调用的名字，从哪里来

打印格式是：

```
3: syscall read -> 1023
```

这里有系统调用的名字 `read`。但 `syscall()` 函数里只有编号 `num`，没有名字。

解决方法：建一个字符串数组，下标是编号，值是名字，就像函数指针表一样：

```c
static char *syscall_names[] = {
[SYS_fork]   "fork",
[SYS_exit]   "exit",
[SYS_read]   "read",
// ...
};
```

需要打印时，用 `syscall_names[num]` 取出名字。这个数组也加在 `kernel/syscall.c` 里。

------

### 4. `trace` 命令是一个用户程序，它怎么工作

你在概览里看到的用法是：

```
$ trace 32 grep hello README
```

`trace` 本身是一个用户程序（`user/trace.c`），它的工作分两步：

第一步，调用 `trace(32)` 这个系统调用，把 mask 告诉内核，内核把它存进当前进程的 `struct proc` 里。

第二步，调用 `exec("grep", ...)` 把自己变身成 `grep hello README`。`exec` 会替换当前进程的代码和数据，但 `struct proc` 里的 `mask` 字段不受影响，依然保留。

于是 `grep` 开始运行，它每次调用系统调用时，内核都会检查这个进程的 `mask`，发现有追踪就打印。

这个流程用图来看：

```
用户输入：$ trace 32 grep hello README
                    │
                    ▼
            ┌───────────────┐
            │  shell 进程   │  fork + exec("trace", ...)
            └───────┬───────┘
                    │ fork
                    ▼
     ┌──────────────────────────┐
     │      trace 进程（pid=3） │
     │  tracemask = 0           │  ← 刚创建，还没追踪任何东西
     └──────────┬───────────────┘
                │
                │  调用 trace(32) 系统调用
                │  sys_trace 执行：myproc()->tracemask = 32
                │
                ▼
     ┌──────────────────────────┐
     │      trace 进程（pid=3） │
     │  tracemask = 32          │  ← mask 写入了 struct proc
     └──────────┬───────────────┘
                │
                │  调用 exec("grep", ["grep","hello","README"])
                │  代码和数据被替换成 grep 的内容
                │  struct proc 保留，tracemask 不受影响
                │
                ▼
     ┌──────────────────────────┐
     │      grep 进程（pid=3）  │  ← 还是同一个进程，pid 没变
     │  tracemask = 32          │  ← 还是 32，exec 不清零它
     │                          │
     │  grep 每次调用系统调用   │
     │  syscall() 检查 tracemask│
     │  编号5(read)：           │
     │  32 & (1<<5) = 32 ≠ 0   │
     │  → 打印追踪信息          │
     └──────────┬───────────────┘
                │
                │  如果 grep 调用了 fork
                │
        ┌───────┴────────┐
        │                │
        ▼                ▼
┌──────────────┐  ┌──────────────┐
│ grep（pid=3）│  │子进程（pid=4）│
│tracemask=32  │  │tracemask=32  │ ← fork 时复制了 tracemask
│              │  │              │
│继续追踪 read │  │也追踪 read   │ ← 子进程的系统调用也会被打印
└──────────────┘  └──────────────┘
        │                │
        ▼                ▼
3: syscall read -> 1023
3: syscall read -> 0
4: syscall read -> 512   ← 子进程也有输出
```

为什么 grep 要调用多次 read？

```


原因一：read 每次只读一块
─────────────────────────────────────────────
grep 内部有一个固定大小的缓冲区（比如 1024 字节）。
它不会一次性把整个文件读进来，而是循环调用 read，
每次读一块，处理完再读下一块，直到 read 返回 0。

原因二：每次返回的字节数不一定等于缓冲区大小
─────────────────────────────────────────────
xv6 文件系统把磁盘分成固定大小的块（每块 1024 字节）。
文件的数据按块存储，read 每次按块边界返回，
不会跨两个块凑满缓冲区。

所以每次返回多少字节，取决于当前磁盘块里
这个文件的数据实际有多少，不是由缓冲区大小决定的。

read 返回 0 是什么意思？
─────────────────────────────────────────────
不是"读了 0 字节有用数据"，而是文件系统发出的信号：
"文件已经到末尾，没有更多数据了。"
grep 看到返回 0，停止读取。

完整的一次 grep 执行：
─────────────────────────────────────────────

README 文件（共约 2403 字节，分布在三个磁盘块上）

  块 A (1024字节)    块 B (1024字节)    块 C (1024字节)
  ┌─────────────┐   ┌─────────────┐   ┌─────────────┐
  │README:1023字│   │README: 971字│   │README: 409字│
  │             │   │       + 53空│   │       +615空│
  └─────────────┘   └─────────────┘   └─────────────┘
         │                 │                 │
         ▼                 ▼                 ▼
  第1次 read         第2次 read         第3次 read
  返回 1023          返回 971           返回 409

         第4次 read：文件读完，返回 0，grep 停止

对应 trace 32 的输出：
  3: syscall read -> 1023   ← 块A，读了 1023 字节
  3: syscall read -> 971    ← 块B，读了 971 字节
  3: syscall read -> 409    ← 块C，读了 409 字节
  3: syscall read -> 0      ← 到末尾，停止
```



### 5. fork 出来的子进程为什么必须继承 mask

你在 Lab 1 的 pingpong 里用过 `fork`。`fork` 会把当前进程完整复制一份，产生一个子进程。子进程拿到的是父进程内存的一份拷贝，包括代码、数据、打开的文件。

但 `struct proc` 不是内存的一部分——它是内核维护的数据结构。

`fork` 在复制进程的时候，会专门处理 `struct proc` 里的字段，把父进程的很多字段复制给子进程（比如打开的文件列表、当前目录等），**但不是全部字段都自动复制。**

你新加的 `tracemask` 字段，内核不知道要复制它——因为你刚刚才加进去，`fork` 的代码不知道有这个字段。

**如果不手动加一行复制逻辑，子进程的 `tracemask` 就是 0，也就是"不追踪任何系统调用"。**

这会导致什么问题？看这个测试场景：

```
$ trace 2 usertests forkforkfork
```

`usertests forkforkfork` 这个程序会不断调用 `fork` 创建子进程。如果子进程不继承 `tracemask`，那父进程 fork 出来的子进程调用 `fork` 时不会打印，子进程再 fork 出来的孙进程也不会打印——输出就只有最顶层进程的一行，和正确结果差得很远。

**所以需要在 `kernel/proc.c` 的 `fork` 函数里，在复制父进程信息的地方，手动加一行：**

```c
np->tracemask = p->tracemask;   // 子进程继承父进程的追踪掩码
```

`p` 是父进程的 `struct proc` 指针，`np` 是新创建的子进程的 `struct proc` 指针。这一行执行完之后，子进程和父进程的 `tracemask` 完全一致，后续子进程里的系统调用也会被追踪。

**这也是一个通用的模式：** 以后你只要在 `struct proc` 里加了新字段，就要问自己——这个字段需不需要让子进程继承？如果需要，就去 `fork` 函数里加一行复制。

------

## 二、功能目标

实现 `trace` 系统调用及配套的用户程序，使得：

```
$ trace 32 grep hello README
3: syscall read -> 1023
3: syscall read -> 966
3: syscall read -> 70
3: syscall read -> 0
```

追踪多个系统调用时，mask 的多个位同时置 1 即可，比如同时追踪 `read`（编号5）和 `write`（编号16）：

```
mask = (1 << 5) | (1 << 16) = 32 + 65536 = 65568
```

`trace 65568 grep hello README` 就会同时打印所有 `read` 和 `write` 的调用。

------

## 三、实现步骤

从功能倒推，总共需要改动 7 个地方，下面逐一讲解。

------

### 第一步：在 `kernel/proc.h` 里给进程加一个字段

**为什么：** 内核需要记住每个进程的 `tracemask`，存放位置是 `struct proc`。

打开 `kernel/proc.h`，在 `struct proc` 的末尾加一行：

```c
struct proc {
  // ... 原有字段不动 ...
  char name[16];               // Process name (debugging)
  int tracemask;               // 新增：trace 的过滤掩码，0 表示不追踪
};
```

加在哪里都可以，加在 `name` 后面即可。

------

### 第二步：在 `kernel/syscall.h` 里分配编号

**为什么：** `trace` 这个系统调用需要一个唯一的编号，现有最大编号是 21，所以分配 22。

```c
#define SYS_trace  22
```

加在文件最后一行。

------

### 第三步：在 `kernel/syscall.c` 里做三件事

**第一件：加 extern 声明**

在函数声明区已有的 21 行末尾加一行：

```c
extern uint64 sys_trace(void);
```

**第二件：在函数指针表里加一行**

```c
[SYS_trace]   sys_trace,
```

**第三件：加系统调用名字数组，并修改 `syscall()` 函数打印追踪信息**

在函数指针表下方加一个名字数组：

```c
static char *syscall_names[] = {
[SYS_fork]    "fork",
[SYS_exit]    "exit",
[SYS_wait]    "wait",
[SYS_pipe]    "pipe",
[SYS_read]    "read",
[SYS_kill]    "kill",
[SYS_exec]    "exec",
[SYS_fstat]   "fstat",
[SYS_chdir]   "chdir",
[SYS_dup]     "dup",
[SYS_getpid]  "getpid",
[SYS_sbrk]    "sbrk",
[SYS_pause]   "pause",
[SYS_uptime]  "uptime",
[SYS_open]    "open",
[SYS_write]   "write",
[SYS_mknod]   "mknod",
[SYS_unlink]  "unlink",
[SYS_link]    "link",
[SYS_mkdir]   "mkdir",
[SYS_close]   "close",
[SYS_trace]   "trace",
};
```

然后修改 `syscall()` 函数，在调用完处理函数之后加检查：

```c
void syscall(void) {
  int num;
  struct proc *p = myproc();

  num = p->trapframe->a7;
  if(num > 0 && num < NELEM(syscalls) && syscalls[num]) {
    p->trapframe->a0 = syscalls[num]();

    // 新增：检查这次系统调用是否需要打印
    if(p->tracemask & (1 << num)){
      printf("%d: syscall %s -> %d\n",
             p->pid, syscall_names[num], p->trapframe->a0);
    }

  } else {
    printf("%d %s: unknown sys call %d\n", p->pid, p->name, num);
    p->trapframe->a0 = -1;
  }
}
```



**`p->tracemask & (1 << num)` 是什么意思：**

`1 << num` 把整数 1 左移 `num` 位，得到一个只有第 `num` 位是 1 的数。用 `&` 和 `tracemask` 做按位与，如果结果不是 0，说明 `tracemask` 的第 `num` 位是 1，也就是这个系统调用需要追踪。

------

### 第四步：在 `kernel/sysproc.c` 里写 `sys_trace`

**为什么：** 这是 `trace` 系统调用在内核里的实际实现，作用是把用户传进来的 mask 存进当前进程的 `tracemask` 字段。

```c
uint64
sys_trace(void)
{
  int mask;
  argint(0, &mask);           // 取出用户传来的第 0 个参数，存进 mask
  myproc()->tracemask = mask; // 把 mask 记录到当前进程的结构体里
  return 0;
}
```

------

### 第五步：在 `kernel/proc.c` 的 fork 里继承 mask

**为什么：** 子进程通过 `fork` 创建，如果不复制 `tracemask`，子进程的系统调用就不会被追踪。

打开 `kernel/proc.c`，找到 `fork` 函数（xv6-labs-2024 里叫 `kfork`），在复制父进程信息的部分加一行：

```c
np->tracemask = p->tracemask;  // 子进程继承父进程的 tracemask
```

加在哪里：找到 `kfork` 函数里 `safestrcpy(np->name, p->name, sizeof(p->name));` 这一行附近，加在它后面即可。

------

### 第六步：在 `user/user.h` 里声明函数

打开 `user/user.h`，在系统调用声明列表末尾加一行：

```c
int trace(int);
```

------

### 第七步：在 `user/usys.pl` 里加入口

打开 `user/usys.pl`，在末尾加一行：

```pl
entry("trace");
```

------

### 第八步：写 `user/trace.c`

这是用户程序本身。它做两件事：调用 `trace(mask)` 打开追踪，然后 `exec` 成目标命令。

```c
#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

int main(int argc, char *argv[])
{
    // 至少需要：trace <mask> <命令>，共3个参数
    if(argc < 3){
        fprintf(2, "Usage: trace <mask> <command> [args...]\n");
        exit(1);
    }

    // 把第一个参数（mask 字符串）转成整数
    int mask = atoi(argv[1]);

    // 调用 trace 系统调用，把 mask 告诉内核
    if(trace(mask) < 0){
        fprintf(2, "trace: trace failed\n");
        exit(1);
    }

    // 把自己替换成目标命令
    // argv[2] 是命令名，&argv[2] 是从命令名开始的参数数组
    exec(argv[2], &argv[2]);

    // 能走到这里说明 exec 失败了
    fprintf(2, "trace: exec %s failed\n", argv[2]);
    exit(1);
}
```

------

### 第九步：在 Makefile 里加入 `_trace`

打开 `Makefile`，在 `UPROGS` 列表末尾加一行：

```makefile
$U/_trace\
```

------

## 四、如何运行和验证

**第一步：确认七个文件都改了**

```
kernel/proc.h      ← 加了 tracemask 字段
kernel/syscall.h   ← 加了 SYS_trace 22
kernel/syscall.c   ← 加了 extern 声明、表项、名字数组、打印逻辑
kernel/sysproc.c   ← 加了 sys_trace 函数
kernel/proc.c      ← fork 里加了继承 tracemask
user/user.h        ← 加了 trace(int) 声明
user/usys.pl       ← 加了 entry("trace")
user/trace.c       ← 新建文件
Makefile           ← 加了 $U/_trace\
```

**第二步：编译**

```bash
cd ~/xv6-labs-2024
make qemu
```

**第三步：手动验证**

xv6 启动后，追踪 `read` 系统调用（编号5，mask=32）：

```
$ trace 32 grep hello README
3: syscall read -> 1023
3: syscall read -> 966
3: syscall read -> 70
3: syscall read -> 0
```

追踪 `fork` 系统调用（编号1，mask=2）：

```
$ trace 2 usertests forkforkfork
...
6: syscall fork -> 7
6: syscall fork -> 8
...
```

不追踪时正常运行，没有额外输出：

```
$ grep hello README
（正常输出，无追踪信息）
```

Ctrl-A 然后 X 退出 xv6。

**第四步：用测试脚本验证**

```bash
./grade-lab-util trace
```

看到：

```
== Test trace 32 grep == trace 32 grep: OK
== Test trace all grep == trace all grep: OK
== Test trace nothing == trace nothing: OK
== Test trace children == trace children: OK
```

四项全部 OK，任务一完成。

------

任务一到这里讲完了。确认理解之后告诉我，我们进入**任务二 `sysinfo`**。