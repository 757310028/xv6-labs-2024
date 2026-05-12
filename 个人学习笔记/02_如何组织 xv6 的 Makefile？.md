# 入门：简单了解Makefile

## 为什么你现在需要了解 Makefile

你在第0阶段做了一件事：打开 Makefile，在 UPROGS 列表里加了一行 `$U/_hello\`。

你当时是照着步骤做的，知道"要加这一行"，但可能还没搞清楚：这一行为什么能让 `make` 去编译你的程序？`$U` 是什么？那个反斜杠 `\` 是什么意思？

后面每一个 Lab，你都要重复这个操作。如果不理解这些，你每次改 Makefile 都是在"照抄"，一旦出了问题（比如编译报错、新程序没被编译进去），你没有能力判断是哪里写错了。

所以这里只讲你在 xv6 里**实际会碰到的** Makefile 知识，不展开讲 Makefile 的全部语法。

------

## 一、背景：为什么需要 Makefile 这个东西

你现在的 xv6 目录下有几十个 `.c` 文件。如果每次你改了一个文件，都要手动输入一长串 `gcc` 编译命令，非常麻烦，而且你还得记住哪些文件依赖哪些文件、编译顺序是什么。

为了解决这个问题，有人发明了一个工具：你把"哪些文件需要编译、用什么命令编译、文件之间的依赖关系"写进一个配置文件，以后只需要输入一个命令，工具自动读取配置文件、按顺序完成所有编译步骤。

这个配置文件就叫 **Makefile**，那个命令就是 **make**。

------

## 二、Makefile 的三个核心概念

### 概念一：变量

你在 xv6 的 Makefile 里看到的第一行就是：

```makefile
K=kernel
U=user
```

这是在定义变量。`K` 的值是字符串 `kernel`，`U` 的值是字符串 `user`。

使用变量时要加 `$` 和括号：`$(K)` 就等于 `kernel`，`$(U)` 就等于 `user`。

但你还看到了 `$U` 这种写法（没有括号）。这是一个简写：当变量名**只有一个字母**时，可以省略括号，直接写 `$U`。效果和 `$(U)` 完全一样，都是 `user`。

所以 `$U/_hello` 展开后就是 `user/_hello`。

------

### 概念二：规则

Makefile 的核心是"规则"，每条规则的格式是：

```
目标: 依赖
	命令
```

含义是：**要生成"目标"这个文件，需要先有"依赖"这些文件，然后执行"命令"**。

注意命令那一行**必须用 Tab 缩进**，不能用空格，这是 Makefile 的强制要求。

举一个 xv6 里的真实例子：

```makefile
_%: %.o $(ULIB)
	$(LD) $(LDFLAGS) -T $U/user.ld -o $@ $< $(ULIB)
```

这条规则的意思是：要生成任意一个以 `_` 开头的文件（比如 `_hello`），需要先有对应的 `.o` 文件（比如 `hello.o`）和 `$(ULIB)` 里列出的库文件，然后用 `ld` 命令把它们链接在一起。

`%` 是通配符，匹配任意名字。`$@` 代表目标文件名，`$<` 代表第一个依赖文件名，这是 Makefile 里的内置变量。

------

### 概念三：多行变量里的反斜杠

你在 UPROGS 里看到每行末尾有 `\`：

```makefile
UPROGS=\
	$U/_cat\
	$U/_echo\
	$U/_hello\
```

原因是：Makefile 默认一行是一条完整的内容。但 UPROGS 列表很长，全写在一行太难读。反斜杠 `\` 的作用是告诉 make：**这行还没结束，下一行是它的延续**。

所以上面三行，在 make 眼里等价于：

```makefile
UPROGS= $U/_cat $U/_echo $U/_hello
```

注意：**最后一行不需要加 `\`**，因为最后一行后面没有内容需要延续了。如果你在最后一行加了 `\`，make 会去读下一行，但下一行是别的内容，就会出错。

------

## 三、串起来理解 UPROGS 那段

现在再看 UPROGS 那段，应该能完全看懂了：

```makefile
UPROGS=\
	$U/_cat\
	$U/_echo\
	$U/_hello\
```

这是在定义一个变量 `UPROGS`，它的值是一串文件名：`user/_cat user/_echo user/_hello`。

再往下找，你会看到：

```makefile
fs.img: mkfs/mkfs README $(UPROGS)
	mkfs/mkfs fs.img README $(UPROGS)
```

这是一条规则：要生成 `fs.img`（xv6 的磁盘镜像文件），依赖的文件里包含 `$(UPROGS)` 展开后的所有程序。也就是说，**UPROGS 列表里有哪些程序，那些程序就会被打包进 xv6 的文件系统**。

这就是为什么加一行 `$U/_hello\` 之后，xv6 里就能运行 `hello` 命令——它被编译出来，又被打包进了磁盘镜像。

------

## 四、你实际需要操作的只有一件事

理解了上面这些，你在每个 Lab 里需要对 Makefile 做的事情只有一件：

在 UPROGS 列表里加一行 `$U/_你的程序名\`，注意反斜杠和格式与上下行保持一致。

其余的规则 make 会自动处理：它看到 UPROGS 里有 `_sleep`，会自动去找 `user/sleep.o`，而 `user/sleep.o` 需要从 `user/sleep.c` 编译来。你只需要保证 `user/sleep.c` 存在，Makefile 里已经写好了规则会处理后续的一切。

------

# 深入：如何组织xv6的makefile？

### 一、从最根本的问题出发

你输入 `make qemu`，xv6 就启动了。

那么在这个命令背后，**最终需要产出什么**？

QEMU 是一个模拟器，它模拟一台 RISC-V 计算机。要让这台虚拟计算机跑起来，你需要给它提供两样东西：

1. **一个内核文件**——告诉这台虚拟计算机，开机之后该执行什么代码
2. **一个磁盘镜像文件**——虚拟计算机的"硬盘"，里面存放着 `ls`、`echo`、`hello` 这些用户程序

所以 Makefile 的终极目标就是产出这两个文件：`kernel/kernel` 和 `fs.img`。

**整个 Makefile 的所有内容，都是在解决"怎么生成这两个文件"这一件事。**

------

### 二、拆解第一个目标：kernel/kernel 怎么来

内核是一个可以在 RISC-V 上运行的二进制文件。要生成它，需要先把所有的内核源代码编译出来，再把它们合并成一个文件。

这引出了两个需要解决的问题：

**问题一：内核由哪些源文件组成？**

内核的功能很多：管理内存、管理进程、处理文件系统、处理中断……每一块功能对应一个 `.c` 文件。把所有这些 `.c` 文件分别编译，会得到一堆 `.o` 文件（目标文件）。

所以 Makefile 需要有一个地方，把所有内核 `.o` 文件都列出来。

**问题二：这些 .o 文件怎么合并成一个内核？**

把多个 `.o` 文件合并成一个可执行文件，这个操作叫"链接"，由链接器完成。链接器需要知道：从哪个函数开始执行、各段代码放在内存的哪个地址。这些信息写在一个"链接脚本"里，xv6 的内核链接脚本是 `kernel/kernel.ld`。

------

### 三、拆解第二个目标：fs.img 怎么来

磁盘镜像文件是一个模拟硬盘的文件，里面需要装有用户程序。要生成它，需要：

**先有用户程序可执行文件**，再把它们打包进磁盘镜像。

这又引出两个问题：

**问题一：用户程序怎么编译？**

首先，我们需要知道一件事：**用户程序不能像普通 Linux 程序那样编译**

你写一个普通 C 程序，里面调用了 `printf`。但 `printf` 这个函数不是你写的，你只是调用了它。那它在哪里？

它在 Linux 系统里预先准备好的一个文件里，这个文件叫 **C 标准库**。你的程序编译时，编译器会自动把你的代码和这个库文件合并在一起，`printf` 才能被找到并正常运行。这个合并的过程叫**链接**。

------

现在问题来了。

`printf` 的内部实现，最终需要调用操作系统提供的功能，才能把字符显示到屏幕上。Linux 的 `printf` 调用的是 Linux 的系统调用。

xv6 是一个不同的操作系统，它的系统调用和 Linux 的不一样，接口不同、编号不同。

所以，**Linux 的 C 标准库在 xv6 上根本没法用**，就像一个为 A 型插座设计的插头，插不进 B 型插座。

------

xv6 的解决方式是：自己写了一套最简单的用户库，替代 Linux 的 C 标准库。这套库包含四个文件：

- `ulib.c`：提供 `strcpy`、`strlen`、`memset` 这类基础字符串和内存操作函数
- `printf.c`：提供 `printf` 函数，但内部调用的是 xv6 自己的系统调用
- `umalloc.c`：提供 `malloc` 和 `free`，内存分配功能
- `usys.S`：提供所有系统调用的入口，比如 `write`、`exit`、`fork`。这个文件不是手写的，是由 `usys.pl` 脚本自动生成的

------

所以，xv6 里每个用户程序编译时，不能链接 Linux 的库，而是必须链接这四个文件。

你在 Makefile 里看到的 `ULIB` 变量，存的就是这四个文件：

```makefile
ULIB = $U/ulib.o $U/usys.o $U/printf.o $U/umalloc.o
```

每次链接用户程序时，都会把 `$(ULIB)` 一起带上，这样你在 `hello.c` 里调用 `printf`，链接器才能找到 `printf` 的实现。

**问题二：用户程序怎么打包成磁盘镜像？**

xv6 自己写了一个工具 `mkfs`，专门用来把一批文件打包成 xv6 文件系统格式的磁盘镜像。这个工具本身也是一个 C 程序，需要先编译出来，才能用它来打包。

mkfs 是干什么的

先从一个问题出发：xv6 启动之后，你输入 `ls`，能看到文件列表。输入 `hello`，能运行你写的程序。

这些文件存在哪里？

存在 `fs.img` 里。这是一个文件，在你的 Ubuntu 上看起来就是普通的一个文件，但它的内部结构是按照 xv6 文件系统的格式组织的。QEMU 启动时把它挂载为虚拟硬盘，xv6 就能从里面读取文件。

------

那 `fs.img` 是怎么来的？

你编译出了 `user/_hello`、`user/_ls`、`user/_echo` 这些可执行文件。但这些文件现在只是散落在你 Ubuntu 的目录里，不在 xv6 文件系统里。

你需要一个工具，把这些文件**按照 xv6 文件系统的格式打包**，写进 `fs.img`。

这个工具就是 **mkfs**（make filesystem，制作文件系统）。

------

mkfs 本身是一个 C 程序，源代码是 `mkfs/mkfs.c`。它运行在你的 Ubuntu 上，读取所有用户程序文件，然后创建出一个符合 xv6 文件系统格式的 `fs.img`。

Makefile 里对应的这两行就是在做这件事：

```makefile
# 第一步：把 mkfs.c 编译成可执行工具
mkfs/mkfs: mkfs/mkfs.c
    gcc -I. -o mkfs/mkfs mkfs/mkfs.c

# 第二步：用这个工具，把所有用户程序打包成 fs.img
fs.img: mkfs/mkfs README $(UPROGS)
    mkfs/mkfs fs.img README $(UPROGS)
```

第一步先把 mkfs 这个工具本身编译出来，第二步才能用这个工具去生成 `fs.img`。

------

注意 `mkfs.c` 的头部引用的是普通 Linux 库（`stdio.h`、`stdlib.h`），不是 xv6 的库。这是因为 mkfs 是运行在你的 Ubuntu 上的工具，不是运行在 xv6 里的程序，所以用普通 `gcc` 编译、链接普通 Linux 库就够了。

------

### 四、还有一件事：怎么启动 QEMU

有了 `kernel/kernel` 和 `fs.img`，还需要告诉 QEMU：用什么机器类型、给多少内存、内核文件在哪里、磁盘文件在哪里。**这些参数需要在 Makefile 里定义好**，执行 `make qemu` 时自动传给 QEMU。

------

### 五、完整的推导结果

把上面的分析汇总，xv6 的 Makefile 需要解决以下几件事，顺序不能乱（后面的步骤依赖前面的结果）：

```
1. 定义变量
   - 内核所有 .o 文件的列表（OBJS）
   - 用户程序列表（UPROGS）
   - 编译工具链、编译参数

2. 编译并链接内核
   - 每个内核 .c → .o
   - 所有 .o + kernel.ld → kernel/kernel

3. 编译用户库
   - ulib.c、printf.c、umalloc.c → .o
   - usys.pl 脚本 → usys.S → usys.o

4. 编译用户程序
   - 每个用户 .c → .o
   - 每个用户 .o + 用户库 → _程序名（可执行文件）

5. 编译 mkfs 工具
   - mkfs/mkfs.c → mkfs/mkfs

6. 生成磁盘镜像
   - mkfs/mkfs + 所有用户程序 → fs.img

7. 启动 QEMU
   - 传入 kernel/kernel 和 fs.img，以及机器参数
```

这七步，就是整个 Makefile 的骨架。

------

### 六、对应到 Makefile 里的代码

现在按照上面的七步，逐段看 Makefile 里的实际代码。

------

#### 第一步：定义变量

##### 1.K/U

```makefile
K=kernel
U=user
```

定义两个变量，`K` 值为 `kernel`，`U` 值为 `user`。后面写路径时用 `$K` 和 `$U` 代替，避免把路径字符串写死到处都是。

```makefile
OBJS = \
  $K/entry.o \
  $K/start.o \
  $K/console.o \
  ...
  $K/virtio_disk.o
```

这是内核所有 `.o` 文件的列表。每行末尾的 `\` 表示这行内容还没结束，下一行是它的延续（上一节讲过）。`OBJS` 展开后就是一串以空格分隔的文件路径。

```makefile
CC = $(TOOLPREFIX)gcc
AS = $(TOOLPREFIX)gas
LD = $(TOOLPREFIX)ld
OBJDUMP = $(TOOLPREFIX)objdump
```

定义编译工具。xv6 运行在 RISC-V 架构上，但你的电脑是 x86 架构，需要用专门的"交叉编译工具链"来编译出 RISC-V 上能运行的代码。`TOOLPREFIX` 是工具链的前缀，拼上 `gcc` 就得到了完整的编译器命令名（比如 `riscv64-unknown-elf-gcc`）。

##### 2.TOOLPREFIX

先从问题出发：你的电脑是 x86 架构，但 xv6 要运行在 RISC-V 架构上。

这两种架构的 CPU 指令集完全不同，x86 的 CPU 看不懂 RISC-V 的指令，反过来也一样。

所以你不能用普通的 `gcc` 来编译 xv6 的代码，普通 `gcc` 编译出来的是 x86 的指令，放到 RISC-V 上根本跑不起来。

你需要一个特殊的编译器：**运行在 x86 上，但编译出 RISC-V 能执行的代码**。这种编译器叫**交叉编译器**。

------

xv6 用的交叉编译器，名字不叫 `gcc`，叫 `riscv64-unknown-elf-gcc`。链接器不叫 `ld`，叫 `riscv64-unknown-elf-ld`。其他工具也一样，都带着 `riscv64-unknown-elf-` 这个前缀。

你会发现，所有工具名字的区别只是前缀不同，后面的部分（`gcc`、`ld`、`objdump`）是一样的。

所以 Makefile 里把这个前缀单独提取成一个变量：

```makefile
TOOLPREFIX = riscv64-unknown-elf-
```

然后用它拼出所有工具的名字：

```makefile
CC = $(TOOLPREFIX)gcc        # riscv64-unknown-elf-gcc
LD = $(TOOLPREFIX)ld         # riscv64-unknown-elf-ld
OBJDUMP = $(TOOLPREFIX)objdump  # riscv64-unknown-elf-objdump
```

这样做的好处是：如果你换了一套工具链，前缀变了，只需要改 `TOOLPREFIX` 这一个地方，不用把每个工具名字都改一遍。

------

**为什么 TOOLPREFIX 不是直接写死，而是自动检测**?

不同的 Linux 发行版，安装的交叉编译器名字可能略有差异。有的叫 `riscv64-unknown-elf-gcc`，有的叫 `riscv64-linux-gnu-gcc`，有的叫 `riscv64-elf-gcc`。

所以 Makefile 里没有直接写死 `TOOLPREFIX`，而是用了一段自动检测的逻辑：

```makefile
ifndef TOOLPREFIX
TOOLPREFIX := $(shell if riscv64-unknown-elf-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
    then echo 'riscv64-unknown-elf-'; \
    elif riscv64-linux-gnu-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
    then echo 'riscv64-linux-gnu-'; \
    else echo "*** Error: Couldn't find a riscv64 version of GCC/binutils." 1>&2; exit 1; fi)
endif
```

逐步解释：

**`ifndef TOOLPREFIX`**：如果 `TOOLPREFIX` 这个变量还没被定义，才执行下面的检测。如果你手动指定了（比如 `make TOOLPREFIX=riscv64-linux-gnu-`），就跳过检测直接用你指定的。

**`$(shell ...)`**：在 Makefile 里执行一段 shell 命令，把命令的输出作为变量的值。

**`if ... then ... elif ... then ...`**：依次尝试几个可能的工具链名字，哪个存在就用哪个的前缀。如果一个都找不到，打印错误信息并退出。

------

对你来说，这段逻辑不需要手动干预。你按照 xv6 的安装文档装好了工具链，Makefile 会自动找到正确的前缀，编译就能正常进行。

**xv6 怎么找到工具链的路径**？

Makefile 里的检测逻辑只是确定了**前缀叫什么名字**，但没有指定这个工具装在哪个目录下。

那 `riscv64-unknown-elf-gcc` 这个命令，系统是怎么找到它在哪里的？

------

这不是 xv6 的工作，这是操作系统的工作。

你在终端里输入任何一个命令，操作系统都需要去找这个命令对应的可执行文件在哪里。它不会搜索整个硬盘，而是只在一个预先指定的目录列表里找。这个目录列表存在一个叫 **PATH** 的环境变量里。

你可以在终端里执行：

```bash
echo $PATH
```

会看到类似这样的输出：

```
/usr/local/sbin:/usr/local/bin:/usr/bin:/bin:/opt/riscv/bin
```

这是用 `:` 分隔的一串目录路径。你输入任何命令，操作系统就按顺序在这些目录里一个个找，找到了就执行，找不到就报"command not found"。

------

所以当 Makefile 里执行 `riscv64-unknown-elf-objdump -i` 时，操作系统会去 PATH 里的每个目录找这个可执行文件。

你按照 xv6 的安装文档装好工具链之后，安装程序会把 `riscv64-unknown-elf-gcc`、`riscv64-unknown-elf-ld` 这些工具放进某个目录（比如 `/opt/riscv/bin`），并且把这个目录加进你的 PATH。

之后你每次输入 `make`，Makefile 里的检测脚本能找到工具，就是因为 PATH 里已经有了那个目录。

------

如果你遇到 `Couldn't find a riscv64 version of GCC/binutils` 这个报错，原因就是工具链安装了，但那个目录没有被加进 PATH，操作系统找不到它。解决方式是手动把那个目录加进 PATH。

##### 3.CFLAGS

```makefile
CFLAGS = -Wall -Werror -O -fno-omit-frame-pointer ...
CFLAGS += -march=rv64gc
CFLAGS += -ffreestanding
CFLAGS += -nostdlib
```

`CFLAGS` 是传给编译器的**参数列表**。`+=` 是在已有内容的基础上追加，不是覆盖。

其中有几个参数值得注意，因为它们直接解释了"为什么 xv6 的代码和普通 C 程序不一样"：

- `-march=rv64gc`：告诉编译器目标是 RISC-V 64位架构，不是你电脑的 x86
- `-ffreestanding`：告诉编译器，这段代码运行在一个没有操作系统的环境里。普通程序运行时，操作系统帮它做了很多初始化；内核没有操作系统帮它，需要自己从头来
- `-nostdlib`：不链接标准 C 库（因为标准 C 库依赖操作系统，而内核本身就是操作系统，不能依赖自己）

##### 4.ULIB

```makefile
ULIB = $U/ulib.o $U/usys.o $U/printf.o $U/umalloc.o
```

这是用户库的文件列表。所有用户程序链接时都需要带上这四个 `.o` 文件。把它们定义成一个变量，后面引用时写 `$(ULIB)` 就够了，不用重复写四遍。

------

#### 第二步：编译并链接内核

```makefile
$K/kernel: $(OBJS) $K/kernel.ld
	$(LD) $(LDFLAGS) -T $K/kernel.ld -o $K/kernel $(OBJS) 
	$(OBJDUMP) -S $K/kernel > $K/kernel.asm
	$(OBJDUMP) -t $K/kernel | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $K/kernel.sym
```

这是一条规则，格式是：

```
目标: 依赖
	命令
```

彻底拆解这条规则

分成三个部分讲：第一行（规则头部）、第二行（链接命令）、第三四行（调试文件生成）。

------

##### 第一行：规则头部

```makefile
$K/kernel: $(OBJS) $K/kernel.ld
```

格式是：**目标: 依赖1 依赖2 ...**

**目标 `$K/kernel`**

`$K` 展开是 `kernel`，所以目标是 `kernel/kernel`，这是要生成的内核可执行文件。

**依赖 `$(OBJS)`**

`OBJS` 在 Makefile 开头定义：

```makefile
OBJS = \
  $K/entry.o \
  $K/start.o \
  $K/console.o \
  $K/printf.o \
  ...
  $K/virtio_disk.o
```

这是所有内核 `.o` 文件的列表，每一个都是某个内核 `.c` 文件编译出来的目标文件。

make 看到这条依赖之后，会先检查 `OBJS` 里每个 `.o` 文件是否存在。如果某个 `.o` 不存在，make 会去找能生成它的规则，先把它生成出来，再回来执行这条规则。

**依赖 `$K/kernel.ld`**

这是链接脚本，告诉链接器：内核加载到内存的哪个地址、各段代码按什么顺序排列。这个文件是手写的，已经存在于项目里，不需要生成。

------

##### 第二行：链接命令

```makefile
$(LD) $(LDFLAGS) -T $K/kernel.ld -o $K/kernel $(OBJS)
```

这是一条 shell 命令，变量展开之后实际执行的是：

```bash
riscv64-unknown-elf-ld -z max-page-size=4096 -T kernel/kernel.ld -o kernel/kernel kernel/entry.o kernel/start.o ...
```

逐个拆解：

**`$(LD)`**

在 Makefile 开头定义：

```makefile
LD = $(TOOLPREFIX)ld
```

展开后是 `riscv64-unknown-elf-ld`，这是 RISC-V 的链接器。链接器的工作是把多个 `.o` 文件合并成一个可执行文件。

**`$(LDFLAGS)`**

在 Makefile 开头定义：

```makefile
LDFLAGS = -z max-page-size=4096
```

这是传给链接器的参数。`-z max-page-size=4096` 的意思是：内存页的最大尺寸是 4096 字节（4KB）。这和 xv6 的内存管理方式对应，xv6 以 4KB 为一页来管理内存。

**`-T $K/kernel.ld`**

`-T` 是链接器的参数，意思是"使用这个文件作为链接脚本"。链接脚本规定了内核被加载到内存的哪个地址、代码段和数据段如何排列。没有这个文件，链接器不知道把内核放在内存的哪里，内核就无法正确启动。

**`-o $K/kernel`**

`-o` 是链接器的参数，意思是"输出文件名是什么"。这里指定输出到 `kernel/kernel`，也就是这条规则的目标文件。

**`$(OBJS)`**

把所有 `.o` 文件传给链接器，链接器把它们合并成一个文件。

------

##### 第三行：生成反汇编文件

```makefile
$(OBJDUMP) -S $K/kernel > $K/kernel.asm
```

**`$(OBJDUMP)`**

在 Makefile 开头定义：

```makefile
OBJDUMP = $(TOOLPREFIX)objdump
```

展开后是 `riscv64-unknown-elf-objdump`。`objdump` 是一个分析工具，能读取可执行文件，把里面的机器码反向翻译成人能看懂的汇编指令。

**`-S` 参数**

让 `objdump` 在输出汇编指令的同时，把对应的 C 源代码也穿插进去。这样你看反汇编时，能同时看到"这段汇编对应的是哪几行 C 代码"。

**`> $K/kernel.asm`**

`>` 是 shell 的重定向符号，把命令的输出写入文件，而不是打印到终端。这里把 `objdump` 的输出保存到 `kernel/kernel.asm`。

这个文件是调试用的，当你需要排查内核问题时，可以打开 `kernel.asm` 查看内核的汇编代码。

------

##### 第四行：生成符号表文件

```makefile
$(OBJDUMP) -t $K/kernel | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $K/kernel.sym
```

这行比较长，分成三段理解。

**`$(OBJDUMP) -t $K/kernel`**

`-t` 参数让 `objdump` 输出符号表。符号表是一张对照表，记录了内核里每个函数、每个变量的名字和它们在内存里的地址。原始输出大概是这样：

```
0000000080000000 g     F .text  0000000000000070 _entry
0000000080000070 g     F .text  000000000000005e start
0000000080007f0c g     F .text  0000000000000038 consoleinit
...
```

**`|`**

竖线是 shell 的管道符，把左边命令的输出，直接作为右边命令的输入，两个命令串联起来处理数据。

**`sed '1,/SYMBOL TABLE/d; s/ .\* / /; /^$$/d'`**

`sed` 是一个文本处理工具，对输入的每一行按照指定规则进行修改。这里传入了三条规则，用 `;` 分隔：

- `1,/SYMBOL TABLE/d`：删除从第一行到包含 `SYMBOL TABLE` 字样那一行之间的所有内容。这是在去掉 `objdump` 输出的文件头信息，只保留实际的符号数据。
- `s/ .* / /`：`s` 是替换命令，格式是 `s/旧内容/新内容/`。这里把每行中间那段复杂的类型信息（函数大小、段名等）替换成一个空格，只保留地址和名字两列，让文件更简洁。
- `/^$$/d`：删除空行。`^` 表示行首，`$` 表示行尾，`^$` 就是从行首直接到行尾、中间没有任何字符的行，也就是空行。这里写两个 `$$` 是因为在 Makefile 里 `$` 有特殊含义，需要写成 `$$` 才能表示一个真正的 `$`。

处理完之后，符号表变成这样的格式：

```
0000000080000000 _entry
0000000080000070 start
0000000080007f0c consoleinit
```

**`> $K/kernel.sym`**

把处理后的符号表写入 `kernel/kernel.sym`。这个文件在调试时用来查询"内存地址 `80007f0c` 对应的是哪个函数"。

------

##### 整体回顾

这条规则做了三件事，因果关系清晰：

```
$(OBJS) 里所有 .o 文件都准备好
          ↓
链接器把它们合并成 kernel/kernel（这是真正要用的内核）
          ↓
顺便生成两个调试用的文件：
  kernel.asm  —— 内核的反汇编，用于查看代码
  kernel.sym  —— 内核的符号表，用于查询地址对应的函数名
```

------

#### 第三步和第四步：编译用户库和用户程序

```makefile
$U/usys.S : $U/usys.pl
	perl $U/usys.pl > $U/usys.S

$U/usys.o : $U/usys.S
	$(CC) $(CFLAGS) -c -o $U/usys.o $U/usys.S
```

系统调用的入口代码不是手写的，而是由一个 Perl 脚本 `usys.pl` 自动生成的。第一条规则：执行 Perl 脚本，生成汇编文件 `usys.S`。第二条规则：把 `usys.S` 编译成 `usys.o`。

```makefile
_%: %.o $(ULIB)
	$(LD) $(LDFLAGS) -T $U/user.ld -o $@ $< $(ULIB)
	$(OBJDUMP) -S $@ > $*.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $*.sym
```

这一条规则是理解用户程序编译的关键，需要细看。

目标是 `_%`，这里 `%` 是通配符，能匹配任意字符串。所以这条规则的意思是：**对于任意一个以 `_` 开头的文件，都用这条规则来生成它**。

当 make 需要生成 `user/_hello` 时，`%` 匹配到 `hello`，于是：

- 依赖变成 `hello.o $(ULIB)`
- 命令里的 `$@` 是 `user/_hello`
- 命令里的 `$<` 是 `hello.o`
- 命令里的 `$*` 是匹配到的部分，即 `hello`，所以 `$*.asm` 是 `hello.asm`

这一条规则用了通配符 `%`，**同时覆盖了所有用户程序的链接步骤**，不需要为每个程序单独写一条规则。

------

#### 第五步：编译 mkfs

```makefile
mkfs/mkfs: mkfs/mkfs.c $K/fs.h $K/param.h
	gcc -Wno-unknown-attributes -I. -o mkfs/mkfs mkfs/mkfs.c
```

注意这里用的是 `gcc`，不是 `$(CC)`。因为 `mkfs` 是运行在你的 Ubuntu 机器上的工具（用来打包文件系统），不是运行在 RISC-V 上的。所以用普通的 x86 `gcc` 编译就够了。

------

#### 第六步：生成磁盘镜像

```makefile
UPROGS=\
	$U/_cat\
	$U/_echo\
	...
	$U/_hello\

fs.img: mkfs/mkfs README $(UPROGS)
	mkfs/mkfs fs.img README $(UPROGS)
```

`UPROGS` 列表定义了要打包进磁盘镜像的用户程序。

`fs.img` 这条规则：依赖是 `mkfs/mkfs`（打包工具）、`README`（文档文件，也会放进文件系统）以及所有用户程序。命令就是调用 `mkfs/mkfs` 把它们全部打包成 `fs.img`。

这也解释了为什么向 `UPROGS` 添加一行就能让新程序出现在 xv6 里：`fs.img` 依赖 `$(UPROGS)`，`$(UPROGS)` 扩展后包含新程序的路径，make 就会去找生成那个路径的规则（也就是上面的 `_%: %.o $(ULIB)` 那条），从而触发编译和链接。

------

#### 第七步：启动 QEMU

```makefile
QEMUOPTS = -machine virt -bios none -kernel $K/kernel -m 128M -smp $(CPUS) -nographic
QEMUOPTS += -global virtio-mmio.force-legacy=false
QEMUOPTS += -drive file=fs.img,if=none,format=raw,id=x0
QEMUOPTS += -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0

qemu: $K/kernel fs.img
	$(QEMU) $(QEMUOPTS)
```

`QEMUOPTS` 是传给 QEMU 的参数，拆开看：

- `-machine virt`：模拟一台 RISC-V 虚拟机
- `-kernel $K/kernel`：指定内核文件
- `-m 128M`：给这台虚拟机 128MB 内存
- `-smp 3`：模拟 3 个 CPU 核心
- `-nographic`：不弹出图形窗口，直接在终端里输出
- `-drive file=fs.img,...`：挂载磁盘镜像

`qemu` 这条规则：依赖 `kernel/kernel` 和 `fs.img`，两者都准备好之后，执行 QEMU 命令启动虚拟机。

------

### 七、整体回顾

现在再看整个构建流程，因果链是完整的：

```
make qemu
  ↓
需要 kernel/kernel   需要 fs.img
  ↓                    ↓
需要 OBJS 里的 .o    需要 mkfs/mkfs 和 UPROGS 里的程序
  ↓                    ↓
需要 kernel/*.c      需要 user/*.c 和 ULIB
  ↓                    ↓
  编译                 编译 + 链接用户库
  ↓                    ↓
  链接成 kernel        mkfs 打包成 fs.img
  ↓                    ↓
        QEMU 启动
```

make 沿着这条依赖链，从目标倒推出需要什么，再从头按顺序执行。你向 `UPROGS` 加一行，就是在这条链上多插入了一个节点，make 自动把这个节点连进去。