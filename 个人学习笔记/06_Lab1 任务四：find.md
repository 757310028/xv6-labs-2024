------

## 06_Lab1 任务四：find

### 【章节导读】

**你已经知道什么：** 你已经完成了 sleep、pingpong、primes，掌握了系统调用的基本用法（`read`、`write`、`fork`、`pipe`、`exit`、`wait`）。你知道文件可以被 `open` 打开，用文件描述符操作。

**这一章要解决什么问题：** 你现在要实现一个 `find` 命令，它能在一个目录里找到所有名字匹配的文件。这需要解决三个之前没遇到过的问题：

第一，"目录"在 xv6 里不是魔法，它本质上也是一个文件，里面存着子文件的名字列表——你需要知道怎么读这个列表；

第二，目录可以嵌套，需要用递归的方式一层一层往下找；

第三，每个目录里都有 `.` 和 `..` 两个特殊项，如果不跳过它们，程序会陷入死循环。

**讲解思路：** 先把文件系统的内部结构讲清楚（目录到底存了什么），再引出读目录的具体 API，然后按功能拆解实现步骤，每一步附带对应代码。

**学完之后你能做什么：** 能独立实现遍历整个目录树、读取目录内容、判断文件类型、递归深入子目录这一整套操作。这是后续 Lab 里操作文件系统的基础。

------

### 一、背景知识

#### 1. 目录在磁盘上到底存了什么

你已经知道 `open("readme.txt", O_RDONLY)` 可以打开一个文件。但你有没有想过：操作系统是怎么通过 `"readme.txt"` 这个名字找到磁盘上对应的数据的？

操作系统在磁盘上用一种叫 **inode** 的数据结构来记录每个文件的元信息（文件大小、类型、数据存在哪几个磁盘块里）。每个 inode 有一个编号，叫 **inode number**（简称 inum）。

文件的实际数据和文件的名字是分开存的。名字不存在 inode 里，而是存在目录里。

目录本质上是一个普通文件，里面存的是一张表格。这张表格的每一行记录两件事：

- 一个文件名（最长 14 个字符，xv6 里叫 `DIRSIZ`）
- 这个文件名对应的 inode 编号（inum）

这个"一行"在 C 里对应一个叫 `struct dirent` 的结构体，定义在 `kernel/fs.h`：

```c
struct dirent {
  ushort inum;        // inode 编号，0 表示这一项是空的（已删除或未使用）
  char name[DIRSIZ];  // 文件名，最长 14 个字符
};
```

所以当你 `open` 一个目录时，你得到的是这张表格的文件描述符。对这个 fd 反复调用 `read`，每次读出一个 `struct dirent`，就是在逐行扫描这张表格。

------

#### 2. stat 能告诉你什么

你现在面对一个路径字符串，比如 `"user/a"`。你不知道它是文件还是目录。**在进行任何操作之前，你必须先知道它是什么类型**——是文件就比较名字，是目录就读它的内容继续往下找。

`stat` 系统调用专门用来查询**一个路径对应的文件信息**，它把结果填进一个 `struct stat` 里（定义在 `kernel/stat.h`）：

```c
struct stat {
  int dev;      // 这个文件在哪个磁盘设备上
  uint ino;     // inode 编号
  short type;   // 文件类型：T_FILE=2（普通文件）、T_DIR=1（目录）、T_DEVICE=3（设备）
  short nlink;  // 有多少个目录项指向这个 inode（链接数）
  uint64 size;  // 文件大小（字节）
};
```

其中 `type` 字段就是你需要的：通过它判断当前路径是文件还是目录。

调用方式：

```c
struct stat st;
stat("user/a", &st);   // 把 "user/a" 的信息填入 st
// 之后用 st.type 判断类型
```

------

#### 3. 怎么读出目录里的所有条目

知道了目录是一张 `dirent` 表格，你现在面临的问题是：怎么把这张表格全部读出来？

步骤和读普通文件完全一样：

```c
int fd = open("some/dir", O_RDONLY);  // 打开目录，得到 fd

struct dirent de;
while(read(fd, &de, sizeof(de)) == sizeof(de)){
    // 每次读出一个 dirent
    // de.name 是文件名，de.inum 是 inode 编号
    // de.inum == 0 表示这个位置是空的（跳过）
}
close(fd);
```

每次 `read` 读出一个 `struct dirent`，直到 `read` 返回值不等于 `sizeof(de)` 为止（说明目录里没有更多条目了）。

------

#### 4. 怎么拼出子文件的完整路径

读出目录条目后，你拿到的是一个文件名 `de.name`，比如 `"b.txt"`。但你需要的是完整路径，比如 `"user/b.txt"`，才能对它继续调用 `stat` 或 `open`。

拼接方式：父目录路径 + `"/"` + 文件名。

```c
char buf[512];
char *p;

strcpy(buf, path);        // 先把父目录路径复制进去，比如 "user"
p = buf + strlen(buf);    // p 指向字符串末尾
*p++ = '/';               // 在末尾添加斜杠，p 再往后移一位
memmove(p, de.name, DIRSIZ);  // 把文件名复制进来，该函数的使用方法在最底部讲解
//DIRSIZ这里代表文件名字的所占用的内存大小（文件名是字符串）
p[DIRSIZ] = 0;            // 手动加上字符串结束符
// 此时 buf 的内容是 "user/b.txt"
```

拼好路径之后，就可以对 `buf` 调用 `stat`，知道它是文件还是子目录，继续处理。

------

#### 5. 为什么必须跳过 `.` 和 `..`

每个目录里，操作系统固定会放两个特殊的目录项：

- `.` 指向当前目录自己
- `..` 指向父目录

如果你遍历目录条目时没有跳过这两个，程序遇到 `.` 时会再次进入当前目录，无限循环下去，直到栈溢出崩溃。

跳过方式是用 `strcmp` 比较名字：

```c
if(strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0)
    continue;//跳过当前循环，进入下一轮循环
```

`strcmp(a, b)` 返回 0 表示两个字符串完全相同。

------

#### 6. 递归遍历的必要性

目录可以嵌套：`a/` 里面有 `b/`，`b/` 里面有 `c/`，层数不确定。

处理这种结构，最直接的方式是：当遇到一个条目是目录时，对它调用自己（递归）。这样不管目录嵌套多少层，代码都能自动往深处走，直到遇到的全是普通文件为止。

------

### 二、功能目标

在 xv6 shell 里输入 `find <目录路径> <文件名>`，程序从指定目录出发，递归搜索整棵目录树，把所有名字匹配的文件的完整路径打印出来，每个路径一行：

```
$ find . b
./b
./a/b
```

出错情况：

- 如果参数数量不对，打印用法提示，退出。
- 如果路径无法打开或 stat 失败，打印错误信息，继续。

------

### 三、实现步骤

#### 第一步：检查参数，保证输入合法

程序入口是 `main`，接收两个参数：目录路径和要查找的文件名。参数不够就没办法工作，直接报错退出。

```c
int main(int argc, char *argv[])
{
    if(argc != 3){
        fprintf(2, "Usage: find <path> <name>\n");
        exit(1);
    }
    find(argv[1], argv[2]);
    exit(0);
}
```

------

#### 第二步：打开路径，获取它的类型

写一个 `find(char *path, char *name)` 函数，处理单个路径。进函数后第一件事是弄清楚这个路径是什么类型。

首先 `open` 这个路径，然后用 `fstat` 获取它的信息。`fstat` 和 `stat` 的区别是：`stat` 接收路径字符串，`fstat` 接收已经打开的文件描述符。两者都能拿到 `struct stat`，这里用 `fstat` 是因为文件已经打开了，直接用 fd 更方便。

```c
void find(char *path, char *name)
{
    int fd;
    struct stat st;

    if((fd = open(path, O_RDONLY)) < 0){
        fprintf(2, "find: cannot open %s\n", path);
        return;
    }

    if(fstat(fd, &st) < 0){
        fprintf(2, "find: cannot stat %s\n", path);
        close(fd);
        return;
    }
```

------

#### 第三步：根据类型分支处理

拿到 `st.type` 之后，分两种情况处理。

**情况一：当前路径是普通文件（`T_FILE`）**

这是最简单的情况。你已经有了完整路径 `path`，只需要提取出它的文件名部分，和目标名字 `name` 对比。如果相同，就打印这条路径。

提取文件名：从路径末尾往前扫，找到最后一个 `/`，它后面的部分就是文件名。

```c
    switch(st.type){
    case T_FILE:
    {
        // 从路径末尾往前找最后一个 '/'
        char *p = path + strlen(path);
        while(p >= path && *p != '/')
            p--;
        p++;  // p 现在指向最后一个 '/' 的下一个字符，即文件名开头

        // 比较文件名和目标名，相同则打印完整路径
        if(strcmp(p, name) == 0){
            printf("%s\n", path);
        }
        break;
    }
```

**情况二：当前路径是目录（`T_DIR`）**

这是核心逻辑。需要逐行读出目录里的 `dirent`，跳过空项和 `.` `..`，对剩下的每一项拼出完整路径，然后递归调用 `find`。

```c
    case T_DIR:
    {
        char buf[512];
        char *p;
        struct dirent de;

        // 检查路径长度，防止缓冲区溢出
        //1. 第一个 +1：是为了 '/ ' (路径分隔符)
		//2. DIRSIZ：是为了文件名
		//3. 第二个 +1：是为了 '\0' (字符串结束符)
        if(strlen(path) + 1 + DIRSIZ + 1 > sizeof buf){
            fprintf(2, "find: path too long\n");
            break;
        }

        // 提前把父路径和 '/' 拼好，p 指向 '/' 后面准备填文件名的位置
        strcpy(buf, path);
        p = buf + strlen(buf);
        *p++ = '/';

        // 逐条读取目录项
        while(read(fd, &de, sizeof(de)) == sizeof(de)){
            if(de.inum == 0)          // 跳过空项
                continue;
            if(strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0)
                continue;             // 跳过 . 和 ..，防止死循环

            // 拼出完整路径：buf = path + '/' + de.name
            memmove(p, de.name, DIRSIZ);
            p[DIRSIZ] = 0;

            // 对这个完整路径递归调用 find
            find(buf, name);
        }
        break;
    }
    } // end switch

    close(fd);
}
```

> 为什么会出现if(de.inum == 0) 这种情况？
>
> **因为目录里的条目被删除后，那个位置就变成了“废弃的空位”，系统只是把它的编号改成了 0。**
> 目录文件在磁盘上是一排固定的格子，就像一排储物柜。删除文件不会把柜子扔掉，只是把柜子清空并贴上“无人使用”的标签。
> 我们用一个具体的 ASCII 图来展示这个过程：
> **假设目录里原本有 3 个文件：**
>
> ```text
> +----------------+------------------------+
> |  inode 编号    |      文件名   |
> +----------------+------------------------+
> |      12        |       "apple"          |  <-- 这是第一个文件
> +----------------+------------------------+
> |      15        |       "banana"         |  <-- 这是第二个文件
> +----------------+------------------------+
> |      18        |       "cat.txt"        |  <-- 这是第三个文件
> +----------------+------------------------+
> ```
> **现在，如果你执行 `rm banana` 删除了中间的文件：**
> 系统为了效率，**不会**把后面的文件往前挪，只是把中间那个格子的编号改成 0：
> ```text
> +----------------+------------------------+
> |  inode 编号    |      文件名   |
> +----------------+------------------------+
> |      12        |       "apple"          |  <-- 正常文件
> +----------------+------------------------+
> |       0        |       "banana"         |  <-- 废弃空位！(inum 变成了 0)
> +----------------+------------------------+
> |      18        |       "cat.txt"        |  <-- 正常文件
> +----------------+------------------------+
> ```
> **这时候你的程序去读目录：**
> 1. 读到第一行，`inum` 是 12，正常，处理 `apple`。
> 2. 读到第二行，`inum` 是 0。**这就是那个空位！**
>    *   虽然它还占着地方，虽然名字 "banana" 的残影可能还在，但它已经无效了。
>    *   所以代码里必须写 `if(de.inum == 0) continue;`，直接跳过它。
> 3. 读到第三行，`inum` 是 18，正常，处理 `cat.txt`。
> 简单说，**`inum == 0` 就是系统在说：“这个柜子是空的，别管它。”**



------



### 四、完整代码

```c
#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"
#include "kernel/fs.h"
#include "kernel/fcntl.h"

// 在 path 目录树下，找所有名字等于 name 的文件，打印其完整路径
void find(char *path, char *name)
{
    int fd;
    struct stat st;
    struct dirent de;
    char buf[512], *p;

    // 第一步：打开路径
    if((fd = open(path, O_RDONLY)) < 0){
        fprintf(2, "find: cannot open %s\n", path);
        return;
    }

    // 第二步：获取路径的文件信息
    if(fstat(fd, &st) < 0){
        fprintf(2, "find: cannot stat %s\n", path);
        close(fd);
        return;
    }

    switch(st.type){

    case T_FILE:
        // 第三步（文件分支）：提取文件名，与目标比较
        p = path + strlen(path);
        while(p >= path && *p != '/')
            p--;
        p++;  // p 指向最后一个 '/' 后面，即文件名起始位置

        if(strcmp(p, name) == 0)
            printf("%s\n", path);
        break;

    case T_DIR:
        // 第三步（目录分支）：读取所有目录项，递归处理
        if(strlen(path) + 1 + DIRSIZ + 1 > sizeof buf){
            fprintf(2, "find: path too long\n");
            break;
        }

        // 预先拼好 "path/" 的前缀，p 指向 '/' 后面，后续只需填文件名
        strcpy(buf, path);
        p = buf + strlen(buf);
        *p++ = '/';

        while(read(fd, &de, sizeof(de)) == sizeof(de)){
            if(de.inum == 0)
                continue;
            // 必须跳过 . 和 ..，否则会无限递归
            if(strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0)
                continue;

            // 拼出完整路径：buf = "path/de.name"
            memmove(p, de.name, DIRSIZ);
            p[DIRSIZ] = 0;

            // 递归：不管子项是文件还是子目录，都交给 find 自己判断
            find(buf, name);
        }
        break;
    }

    close(fd);
}

int main(int argc, char *argv[])
{
    // 需要两个参数：目录路径 + 文件名
    if(argc != 3){
        fprintf(2, "Usage: find <path> <name>\n");
        exit(1);
    }

    find(argv[1], argv[2]);
    exit(0);
}
```

------

### 五、如何运行和验证

**第一步：保存文件**

把代码保存到：

```
~/xv6-labs-2024/user/find.c
```

**第二步：修改 Makefile**

打开 `~/xv6-labs-2024/Makefile`，在 `UPROGS` 列表里，在 `$U/_primes\` 后面加一行：

```makefile
$U/_find\
```

**第三步：手动验证**

执行 `make qemu`，xv6 启动后，先建几个测试文件：

```
$ echo > b
$ mkdir a
$ echo > a/b
$ echo > a/bb
```

然后测试：

```
$ find . b
./b
./a/b
```

应该只打印名字恰好等于 `b` 的路径，`a/bb` 不应该出现。

**第四步：用测试脚本验证**

回到 Ubuntu 终端执行：

```bash
./grade-lab-util find
```

看到 `== Test find == find: OK` 代表任务完成，验证通过。

------

## **memmove() 函数讲解**

### **基本功能**

**功能：** 复制内存内容，安全处理源和目的地重叠的情况

**用法：**
```c
void *memmove(void *dst, const void *src, int n);
```

**参数：**
- `dst` - 目的地址（复制到这里）
- `src` - 源地址（从这里复制）
- `n` - 要复制的字节数

**返回值：**
- 返回 `dst`（目的地址）

---

### **为什么需要 memmove？**

想象这个场景：
```c
char buf[10] = "hello";
memmove(buf + 1, buf, 5);  // 把 "hello" 向后挪一位
// 结果：buf 现在是 "hhello\0"
```

如果用普通的 `memcpy` 从前往后复制，会**覆盖源数据**，导致复制错乱！

**memmove 很聪明**：它会检查是否重叠，自动选择最安全的复制方向。

---

### **核心实现逻辑** string.c

```c
void *
memmove(void *dst, const void *src, uint n)
{
  const char *s;
  char *d;

  if(n == 0)
    return dst;                    // ✓ 0字节不复制
  
  s = src;
  d = dst;
  
  // ⚠️ 关键：检查是否有重叠
  if(s < d && s + n > d){          // 源在目的前，且会重叠
    // 【从后往前复制】防止覆盖源数据
    s += n;                        // 移到源末尾
    d += n;                        // 移到目的末尾
    while(n-- > 0)
      *--d = *--s;                 // 倒着复制：先复制最后的字节
  } else
    // 【从前往后复制】正常情况或不重叠
    while(n-- > 0)
      *d++ = *s++;                 // 正向复制：逐字节前进

  return dst;
}
```

---

### **三种场景对比**

#### **场景1：完全不重叠**
```c
char src[5] = "easy";
char dst[5];
memmove(dst, src, 5);
// 结果：dst = "easy"
// 从前往后复制即可 ✓
```

#### **场景2：源在目的前且重叠（危险）**
```c
char buf[10] = "ABCDEF";
memmove(buf + 2, buf, 4);  // 把 "ABCD" 复制到 buf+2
```
- 如果从前往后：`buf` → `ABABDEF`（源被覆盖，错了！）
- **memmove 采用从后往前** → `buf` → `ABABCDEF`（正确！）

#### **场景3：源在目的后**
```c
char buf[10] = "ABCDEF";
memmove(buf, buf + 2, 3);  // 把 "CDE" 复制到 buf 前面
```
- 从前往后复制即可：`buf` → `CDEDEF`（无破坏）

---

### **判断逻辑详解**

```c
if(s < d && s + n > d)  // 两个条件同时满足才触发
```

| 条件        | 含义                 | 重叠?  |
| ----------- | -------------------- | ------ |
| `s < d`     | 源地址在目的前       | -      |
| `s + n > d` | 源的末尾超过目的起点 | ✓ 重叠 |

**图示（地址从左到右递增）：**
```
s  s+n  d  d+n
|---|   |---|    (重叠状态)
源       目的

s  s+n=d d   d+n
|---|       |---|  (接触但不重叠)

    d  d+n  s  s+n
    |---|   |---|  (不重叠，源在后)
```

---

### **使用例子**

**例1：字符串左移（去除首字符）**
```c
#include "user.h"

int main() {
  char buf[20] = "Hello World";
  memmove(buf, buf + 1, 10);  // 删除首字符 'H'
  printf("%s\n", buf);         // 输出：ello World
  return 0;
}
```

**例2：字符串右移（插入字符）**
```c
char buf[20] = "ABC";
memmove(buf + 1, buf, 3);      // "ABC" 向右挪一位
buf[0] = 'X';                   // 插入到首位
printf("%s\n", buf);            // 输出：XABC
```

**例3：数组元素移动**
```c
int arr[10] = {1,2,3,4,5};
memmove(arr + 1, arr, 4 * sizeof(int));  // 前4个元素右移
printf("%d\n", arr[0]);                  // 未定义值
printf("%d\n", arr[1]);                  // 输出：1
```

---

### **与 memcpy 对比**

| 特性     | memmove          | memcpy       |
| -------- | ---------------- | ------------ |
| 功能     | 复制内存         | 复制内存     |
| 重叠处理 | ✓ 安全处理       | ✗ 行为未定义 |
| 速度     | 可能更慢         | 快（不检查） |
| 使用     | 源和目的可能重叠 | 保证不重叠   |

---

### **记住这一点！**

- **memmove = 安全的内存复制**
- 自动检测重叠，选择最优方向
- 源和目的重叠时必须用 `memmove`，不能用 `memcpy`
- 返回目的地址，方便链式操作

就这么简单！👍