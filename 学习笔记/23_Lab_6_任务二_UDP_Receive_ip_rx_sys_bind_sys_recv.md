# 第二十三讲：Lab 6 任务二 ── UDP Receive

------

## 【章节导读】

**我们已经走到了哪里**

上一讲我们完成了网卡驱动的两个空函数，让网卡能收能发。具体来说，接收方向上目前的状态是：

- 网卡收到一帧字节后，硬件把字节 DMA 到主存的某块 buf；
- 中断触发，内核的中断处理路径调到我们写的 `e1000_recv`；
- `e1000_recv` 把那块 buf 从环形数组里取出来，交给协议栈；
- 协议栈 lab 已经写好的代码会判断这帧是不是 IP 包，如果是，剥掉以太网头、检查目的 IP 是不是本机；
- 然后……这份字节就放在那儿了。

**这一讲要解决的问题**

字节进了内核，但还没到用户进程手里——用户进程根本不知道有数据来了。这是任务二要解决的事：**把字节从内核协议栈，递到正在等数据的用户进程的 buf 里。**

倒过来也说过得挺笼统。我们这一讲会一步步推，

- 先想清楚"用户拿到一份网络字节"到底意味着拿到了什么；
- 然后推导内核需要绑定什么、用什么方式绑；
- 每推出一个新需求，就引出一段要写的代码；
- 最后把所有阶段整合成一条完整的链路。

**讲解思路和上一讲的关系**

任务一只跟硬件打交道——环、描述符、寄存器、DMA、中断、驱动。任务二完全在内核内部，跟我们之前在 Lab 2、Lab 1（管道）、Lab 5（地址空间）里碰过的一样东西打交道：系统调用参数、地址空间隔离、进程睡眠唤醒、内核到用户的数据拷贝。如果觉得这一讲的手段很眼熟，那就对了，因为机制本来就是复用的。

**学完之后能做什么**

整条接收链第一次跑通。`make grade` 会在绿——`txone`、`rxone`、`ping0~3`、`dns` 全部 PASS。Lab 6 也就此为止。

------

## 一、从用户视角推导：用户拿到一份字节意味着什么？

任务一收尾的时候，我们用一句话总结过：

> 任务一负责搭"网卡硬件 → 内核字节流"，任务二负责搭"内核字节流 → 用户进程"。

那现在站到"用户进程"这一端往前看，用户拿到了一份字节，到底是拿到了什么？

只拿到一段 payload 是不够的。考虑一个稍微直接的需求：用户收到了一份请求，它想回信。回信意味着至少要知道两件事：

- **在哪里到哪里的语境下，payload 才是用户真正要传输的"业务数据"。**

  ```
  以太网头部 | IP 头部 | UDP 头部 | payload
  ```

- **这份字节是从哪台源机器发来的**——也就是源 IP；
- **是从那台源机器上的哪个用户进程发来的**——也就是源端口号。

> 第二个问题在第二十一讲解释 UDP 端口时讲过：同一台机器上同时跑多进程，各自 IP 不够区分，必须靠端口才知道是给哪个进程的。这个逻辑对发方和收方都一样——回信时也要指明对方的哪个端口。

加上 payload 本身，所以"拿到一份字节"实际上是三件东西：

```
源 IP   +   源端口   +   payload
```

这三样信息，**全都要从内核传到用户进程**。

到这里我们已经知道，用户调一个内核接口（具体叫什么名字先不管），希望调用返回的时候，这三样东西都到了用户手里。

------

## 二、从那样信息推出：用户调用应该长什么样？

接口要返回那样东西。但 C 语言一个函数只能返回一个值，所以我们要让用户**预先准备好接收这三样东西的存储空间，把空间的地址当参数传进去**，让内核来填充。

> 这个推导我们在 Lab 2 任务二（sysinfo）里详细论证过：内核要给用户多个值时，唯一可行的方式是用户传指针进来、内核往指针所指的地方写，返回值只剩错误码（0 / 失败 -1）。

所以接口至少需要这几个参数：

- 一个指针，让内核把"源 IP"写进去；
- 一个指针，让内核把"源端口"写进去；
- 一个指针 + 一个长度，让内核把"payload 的字节"写进去（长度告诉内核 buf 有多大，避免越界）。

但还剩一件事——用户进程凭什么收到这份字节？因为它在等某个端口。同一台机器上跑着多个进程，各自关心不同的端口，内核必须知道**当前这次调用是要拿哪个端口收到的字节**——所以参数里还得有一个：

- 目的端口号，告诉内核"我现在要拿到这个端口的字节"。

把这几个参数排起来：

```
recv(目的端口 dport,
     源IP地址返回 *src,
     源端口返回 *sport,
     payload地址返回 buf,
     buf最多能装 maxlen)
```

返回值：实际拿到的 payload 字节数，出错返回 -1。

到这里我们已经在没有看任何 lab 给的接口规范的情况下，**自己推出了用户接口的样子**。这个推导过程的好处是，等会儿查 lab 给的接口规范时，每个参数为什么存在、为什么是这个类型，我们都能讲清楚。

------

## 三、从用户接口推导：内核需要怎么组织数据？

接口给出来了。下一个问题：**用户调这个接口时，内核拿什么去填那三样东西？**

字节是从协议栈来的。但协议栈是被动的——网卡来了字节就往 IP 层、UDP 层送，它不知道谁在等。用户调接口也是被动的——用户进程往内核里跳一下，然后返回，内核没法主动联系它。

两边都不知道对方，就需要一个**中间存储**：协议栈来了字节就放进去，用户来了就从里头拿。这件事的形状就是一个队列。

但机器上只用一个队列不行，用户 A 在等端口 7000，用户 B 在等端口 8000，如果只有一个队列，用户 A 拿数据时怎么知道队首那份不是自己的？只能挨个翻，万一翻错了更麻烦。

正确的做法是**按端口分组**，每个端口一条队列。这样：

- 用户拿端口 7000 的字节，只看端口 7000 那条队列；
- 字节到内核后，查 UDP 头里的 dport = 8000，就直接扔到端口 8000 那条队列里。

由此就引出了内核需要维护的核心数据结构：

```
端口号 → 队列   这张映射表
```

每条队列里存的是"已经到达但还没被取走的字节"。表的容量我们后面再定。

再往前倒一步，这张表里的项必须事先存在——字节随时可能到达，内核没法在字节到达的瞬间替某个端口建一项——它得提前知道"这个端口有人在管"。

所以用户必须**预先打一个招呼**："我以后要收发到端口 X 的字节，请给我分配一项并准备好队列。"这个提前开门动作就是另一个内核接口：

```
bind(端口号 port)
```

调一次 `bind`，内核就在表里给这个端口分配一个槽位、把队列初始化好。之后字节到了就有地方放，用户调 `recv` 也找得到。如果没 bind 过的端口收到字节，按 lab 要求**直接丢掉**——因为既然没人管，存着也是占内存。

到这里两个用户接口都推出来了，`bind` 和 `recv`，中间存储自然是那张队列。

------

## 四、从内核内部推导：字节怎么找到自己的队列？

我们已经知道字节会被推到"目的端口对应的队列"上。但**字节怎么知道自己的目的端口是几？**

回到上一讲收尾的时候，网卡来了一帧字节，协议栈进入 IP 层时的样子是这样的：

```
──────────┬─────────┬───────────────────────────────
 IP 头    │ UDP 头   │ payload(用户真正要的)    
 20 字节  │ 8 字节   │                          
──────────┴─────────┴───────────────────────────────
```

> 第二十一讲讲过整个数据格式，外面还有 14 字节以太网头；那层在协议栈调到 IP 层之前已经剥掉了，所以这里从 IP 头开始。

IP 头里有一个字段告诉我们**里面装的是什么协议**（UDP / ICMP / 其他）。如果是 UDP，就往后取 8 字节 UDP 头，UDP 头里就有目的端口号 `dport`、源端口号 `sport`。

所以协议栈在 IP 层这段，需要补的逻辑是：

1. 查 IP 头的协议字段——如果不是 UDP，丢掉；
2. 是 UDP，取出 UDP 头；
3. 从 UDP 头读 dport、sport，从已经剥过的 IP 头读源 IP；
4. 拿 dport 去端口表里查队列，扔进去。

第 4 步特别重要："**（我们记录了，源 IP 和源端口），是因为它们，是给用户调 recv 时返回用的**。"——还记得吗？

我们在第一节推用户接口时，第一件事就是"用户要拿源 IP 和源端口"。所以入队时不能只存 payload，还得把源 IP / 源端口一起记下来，否则后面 `recv` 就给不出。

至于"扔进去"具体是什么意思——队列用什么数据结构、字节怎么从协议栈这边交给端口表那边——下面的代码节会说。这里我们明白了"为什么需要这段逻辑"就够了。

------

## 五、从并发场景推导：队列空怎么办？

最后一个推一拉出来的问题，用户调 `recv`，但发现端口的队列里现在一个字节都没有，怎么办？

只有两种选择：

- **立即返回 0 或者错误**——但这样用户得自己写一个循环不停调 `recv`，CPU 在空转。这种行为叫"忙等"，是糟糕的设计。
- **让进程睡眠，等字节来了再叫醒**——这样 CPU 可以让给别的进程干，等数据到了再回来。

显然第二种更合理。

但这件事不能用户自己做——用户进程不知道字节什么时候来。必须由**字节到达的那一方**，也就是协议栈那段，来负责通知。

整个工作模式：

- 用户调 `recv`，发现队列空 → **进入睡眠，挂在"这个端口"上**；
- 字节到达 → 协议栈往队列里压入之后，**叫醒挂在"这个端口"上的进程**；
- 被叫醒的进程回到 `recv` 继续执行 → 这次队列里有东西，取出来走。

> 这个工作模式我们在 Lab 1 任务二（pingpong）里间接遇到过，当时读进程调 `read` 等写进程发字节，`read` 在管道空时就睡，xv6 内核里 `pipe.c` 就是这个模式的标准实现。任务二只是把同样的模式搬到了本地端口队列上。

到这里所有推导都齐了。我们从空的状态推出了：

```
任务一收尾：字节卡在 IP 层 → 用户拿不到
   ↓ 推导
"拿到字节"意味着拿到 源IP + 源端口 + payload 三样
   ↓ 推导
用户接口需要传：目的端口 + 三个返回地址 + 长度
   ↓ 推导
内核需要"端口 → 队列"映射表
   ↓ 推导
表项必须事先存在 → 用户得先 bind
收到的数据包，要记录源IP/源端口一起入队 → recv 时才能返回
队列空 → sleep/wakeup
源 IP/源端口的来源 → 在入队时一并记录
```

接下来看代码。写代码的部分。在此之前没有任何函数名、文件名出现——这是有意的，先把"为什么要有这些东西"讲清楚，再让它们一个个亮出来。

------

## 六、从需求落到代码：每个需求位在哪个文件里

需求一层层分解完毕：

1. 端口表的数据结构、保护它的锁、初始化；
2. 用户接口 `bind` 的实现；
3. 用户接口 `recv` 的实现；
4. 协议栈在 IP 层补 UDP 派发的那一段。

按 xv6 的代码组织习惯：

- **(1)~(3) 是新系统调用相关的代码**，跟 Lab 2 的 `sysproc.c`、Lab 1 的 `sysfile.c` 是一个套路，放在网络相关的系统调用文件——`kernel/net.c`（一些版本把它和 `net.c` 合并，跟着源码走就好）。我们把端口表、`bind`、`recv` 都放在这个文件里。
- **(4) 是协议栈的逻辑**，放在 `kernel/net.c`——`net_rx`、`arp_rx` 这些已经写好的函数都在这个文件里，处理 IP 包的函数叫 `ip_rx`，我们要补完的就是它中间那段。

跨文件协作问题：`ip_rx` 在 `net.c` 里，但端口表在 `net.c`（`sys_bind`/`sys_recv` 在里面）——它要怎么把字节推到那张表上？

答案是按 xv6 一贯的做法，**把"推入队列"这个动作封装成一个函数，声明在 `defs.h`，给 `net.c` 调**。这个函数就是 `sockrecvudp`，实现在 `net.c`，通过 `defs.h` 暴露接口，供 `net.c` 的 `ip_rx` 调。

> 这种封装方式我们在之前几次 lab 里见过多次，Lab 5 cow 里的 `kgetref` / `kaddref`、Lab 3 vmprint 里的 `vmprint` 都是这个套路——在某个文件里实现，在 `defs.h` 暴露接口，其他文件按需调用。

下面这张分工结构图：

- 补充完之后，

- ```
  网卡收到 UDP 包，目的端口=2000
          ↓
  ip_rx（协议栈）
          ↓ 调用
  sockrecvudp(buf, payload_off, payload_len, sip=10.0.2.2, sport=12345, dport=2000)
          ↓
      ────┴────
      ↓       ↓
   找队列      入队   唤醒进程
  (ports[0]) (rx_pkt) (wakeup)
          ↓
  用户进程的 recv(2000, ...) 从队列里取走数据
  ```

```
                       用户进程
                          ↓  bind(port)、recv(port, &src, &sport, buf, n)
                          ↓
   ─────────────────────────────────────────────────────
   │  kernel/net.c                                      │
   │                                                    │
   │   全局状态:                                          │
   │     端口表 ports[]    (端口号 → 队列)                │
   │     一把锁            (保护表 + 队列)                │
   │                                                    │
   │   入口:                                             │
   │     sys_bind   登记一个端口                          │
   │     sys_recv   取数据;空就睡,等被唤醒                │
   │                                                    │
   │   暴露给 net.c 的函数:                              │
   │     sockrecvudp   按 dport 找队列、入队、唤醒         │
   ─────────────────────────┬──────────────────────────
                     	    ↓ 调用
                     		│
   ─────────────────────────┴──────────────────────────
   │  kernel/net.c                                      │
   │                                                    │
   │     ip_rx (已有部分):剥 IP 头、检查目的 IP            │
   │     ip_rx (我们补):                                 │
   │       - 查 IP 头里的协议字段                         │
   │       - 是 UDP → 剥 UDP 头                          │
   │       - 从 UDP 头读 dport / sport                   │
   │       - 调 sockrecvudp,把 buf 交出去                │
   ─────────────────────────────────────────────────────
                     ↑
                     ↑ net_rx 已经写好,会调到 ip_rx
                     ↑
                  e1000_recv (任务一)
```

下面按顺序把每一块代码亮出来。



------

## 七、第①段：端口表

### 7.1 这张表要长什么样

第三节里我们推出来，每个端口一条队列。具体每一项要存什么：

从 `recv` 这端的需求，倒回来推：

- `recv` 要找"这个端口的队列"——所以要存**端口号本身**，便于查找；
- `recv` 要从队列取一份字节——所以要存**队列头指针**；
- 队列长度要限制，lab 要求每个端口最多 16 份字节，防止收发方悬殊时占光内存——所以要存**当前队列长度**；
- 这个槽位是不是空的——要有一个**占用标志**，避免我们把"端口 0"和"未被使用的槽位"搞混。

容量多少？lab 测试里同时活跃的端口只有少数几个，16 项足够。

### 7.2 队列用什么充

第二个是什么？当这一份字节到内核时是怎样表示的？

**硬件级别**（`e1000.c` 中）：网卡将接收到的帧通过 DMA 写入 `rx_bufs[]` 数组中对应槽位的缓冲区，`rx_ring[]` 是与之对应的硬件描述符环，两个数组一一对应。`e1000_recv` 从环里把当前槽的 `char *` 取出来，调 `net_rx(cur_buf, cur_len)` 传给协议栈，然后 `kalloc` 一块新缓冲区还给硬件。

**协议栈级别**（`net.c` 中）：`net_rx` 收到的就是那块 `char *buf`，完整以太网帧原地待在那块内存里，内核没有 mbuf 结构。为了在端口队列里存储已到达但还未被 `recv` 读走的数据包，我们自己定义一个接收条目结构体：

```c
struct rx_pkt {
  char          *buf;         // kalloc 的缓冲区，完整以太网帧的起点
  int            payload_off; // UDP payload 在 buf 中的字节偏移量
  int            payload_len; // UDP payload 的字节数
  uint32         raddr;       // 源 IP（主机字节序）
  uint16         rport;       // 源端口（主机字节序）
  struct rx_pkt *next;        // 链表指针，组成 FIFO 队列
};
```

"队列"就是 `rx_pkt` 通过 `next` 字段串起来的链表。表项里那个"队列头指针"指向链表的第一个 `rx_pkt`。

### 7.3 还得记下源 IP 和源端口

第四节末尾特别强调过：入队时，源 IP / 源端口必须一起记下来，否则后面 `recv` 就给不出。这两个值就存在 `rx_pkt` 自己的 `raddr` 和 `rport` 字段里，由 `sockrecvudp` 在将包入队时填入。

`net.h` 里没有 `struct mbuf`，内核用 `char *` 传递缓冲区。不需要改动 `net.h`。

### 7.4 锁

谁会同时碰这张表？

- 协议栈那一侧：`ip_rx` 经过 `sockrecvudp`，会往队列里追加 `rx_pkt`、唤醒；
- 用户接口那一侧：`sys_bind`、`sys_recv` 也会读写、注册、取队首、睡眠。

`ip_rx` 是中断路径上的代码，可能在任何时候打断 `sys_recv` 的执行。两边并发访问同一张表必须加锁。

一把全局自旋锁就够了——表只有 16 项，不会有性能问题。如果将来负载变高，那是 Lab 7 要解决的事（per-CPU、哈希桶）。

### 7.5 落到代码

`kernel/net.c` 文件头部（include 之后）是这几个定义：

```c
#define NPORTS 16

struct rx_pkt {
  char          *buf;         // kalloc 的缓冲区（完整以太网帧）
  int            payload_off; // UDP payload 在 buf 中的偏移量
  int            payload_len; // UDP payload 的字节数
  uint32         raddr;       // 源 IP（主机字节序）
  uint16         rport;       // 源端口（主机字节序）
  struct rx_pkt *next;
};

struct port_entry {
  int            used;     // 1 = 已被 bind，0 = 空闲槽位
  uint16         port;     // 这一项登记的端口号（主机字节序）
  int            count;    // 当前队列里 rx_pkt 的数量；超过 16 就丢
  struct rx_pkt *head;     // 队列头（FIFO，前出后入）
};

static struct port_entry ports[NPORTS];
static struct spinlock   ports_lock;
```

`NPORTS 16` 这个容量能覆盖测试里同时活跃的端口（ping0\~ping3 + dns）。`rx_pkt` 的 `next` 字段把一份份数据包串成链表，`port_entry.head` 就是链表头，也就是队列的"出口端"。

`netinit` 在 `kernel/main.c` 的 `#ifdef LAB_NET` 块里和 `pci_init()` 一起被调用，负责把锁初始化好：

```c
// kernel/net.c
void
netinit(void)
{
  initlock(&netlock, "netlock");
  initlock(&ports_lock, "sysnet");
}
```

`netlock` 是 net.c 内部原有的锁，`ports_lock` 是我们新增的端口表锁，两把都要在这里初始化。

对应地，`kernel/main.c` 的 `#ifdef LAB_NET` 块要同时调用两者：

```c
// kernel/main.c
#ifdef LAB_NET
    pci_init();
    netinit();
#endif
```

> **如果忘了 `netinit`**：第一次 `acquire(&ports_lock)` 会触发 `acquire` 内部对锁是否已初始化的断言，立刻 panic，现象非常明显，容易定位。

---

## 八、第②段：`sys_bind`

### 8.1 这个调用要做什么

回到第三节的推导，用户调 `bind(port)` 是为了让内核给这个端口分配一个表项、把队列初始化好。具体步骤：

1. 从系统调用参数里把 `port` 取出来；
2. 拿表锁；
3. 看这个 port 是不是已经被 bind 过——是的话不要重复占槽位，直接返回成功（让 `bind` 幂等，多次调用同一个端口不会出错）；
4. 找一个空闲槽位（`used == 0` 的那项）；
5. 标记槽位已用、记下 port、把队列初始化为空；
6. 表满了的话返回 -1。

### 8.2 怎么取系统调用参数

参数 `port` 是 `short`，但 xv6 没有专门的"取 short 参数"工具，直接当 32 位整数取再转 16 位就行。这是 Lab 2 任务一里见过的套路。

### 8.3 代码

加到 `net.c` 文件中（在 `netinit` 后面）：

```c
// 系统调用入口：用户态调用 bind(port) 时进入内核
// 功能：向内核登记"我要监听这个端口"，让协议栈知道把发往该端口的数据包存起来
// 参数：port - 要监听的端口号（0-65535，用户态传的是 int，但有效值只有低16位）
// 返回值：0 成功，-1 失败（表满了）
uint64
sys_bind(void)
{
  int port_arg;
  argint(0, &port_arg);                    // 从 trapframe 中取出第0个参数（用户传入的端口号）
  uint16 port = (uint16) port_arg;         // 转成16位（因为端口号在协议中就是16位，高位截断没问题）

  acquire(&ports_lock);                    // 加锁！防止多个进程同时修改端口表

  // 第1步：检查这个端口是不是已经被 bind 过了
  // 为什么需要检查？因为 bind 要保证幂等性：同一个端口多次 bind 不会出错
  for (int i = 0; i < NPORTS; i++) {       // 遍历所有槽位（NPORTS=16）
    if (ports[i].used && ports[i].port == port) {
      // 找到了：这个槽位正在使用中，且端口号匹配
      // 说明之前已经 bind 过这个端口了
      release(&ports_lock);                // 解锁（记得一定要释放，否则其他进程无法使用）
      return 0;                            // 幂等成功（不是错误，只是告诉你"已经这样了"）
    }
  }

  // 第2步：找一个空闲槽位来存放这个端口的信息
  // 为什么需要循环？因为端口号和数组下标没有直接对应关系（槽位是稀缺资源，只有16个）
  for (int i = 0; i < NPORTS; i++) {
    if (!ports[i].used) {                  // 找到了一个没有被使用的槽位
      // 初始化这个槽位的所有字段
      ports[i].used  = 1;                  // 标记为"已使用"，以后其他人不能再占这个槽位
      ports[i].port  = port;               // 记录端口号（用于后续查找匹配）
      ports[i].count = 0;                  // 当前队列中的包数量（刚 bind，还没有收到任何包）
      ports[i].head  = 0;                  // 队列头指针（NULL = 队列为空）
      release(&ports_lock);                // 解锁（初始化完成，其他人可以访问了）
      return 0;                            // 成功
    }
  }

  // 第3步：遍历完所有16个槽位都没找到空闲的，说明表满了
  // 这意味着同时 bind 的端口超过了 NPORTS（16个），这是一个错误
  release(&ports_lock);                    // 别忘了解锁
  return -1;                               // 返回失败
}
```

### 8.4 这个新系统调用要走完注册流程

> 注意 需要先注意源码中是否已经添加这部分代码

光有函数不够。`bind` 是新增的系统调用，要让用户能调到它，还得打通 xv6 的系统调用机制。这个流程我们在 Lab 2 任务一里完整走过一次，这里只列改动点：

1. **`kernel/syscall.h`**：分配一个新编号
   
   ```c
   #define SYS_bind 29    // 具体数字避开已用编号往后取
   ```
2. **`kernel/syscall.c`**：在 extern 列表里加 `extern uint64 sys_bind(void);`，在 `syscalls[]` 数组里加 `[SYS_bind] sys_bind,`。
3. **`user/usys.pl`**：加 `entry("bind");`，`make` 时会自动翻译成用户侧进入内核的桩代码。
4. **`user/user.h`**：加用户侧原型 `int bind(int port);`。

`recv` 等会儿也走同样四步。`send` 在 lab 6 net 分支里已经实现，但系统调用号常常需要我们补；`unbind` lab 不要求实现，但如果测试程序引用了它，要至少写一个返回 0 的桩。

> **注册流程出错的常见现象**：编译报 `undefined reference to bind`（`usys.pl` 没加）；运行时报 `unknown sys call X`（`syscalls[]` 没注册）；`syscall.h` 编号撞车 → 整个 xv6 启动行为乱掉。哪边报错就查哪边。

---

## 九、第③段：协议栈里补 UDP 派发

### 9.1 字节走到 IP 层时的现状

我们要补的逻辑位于协议栈里处理 IP 包的函数 `ip_rx`。这个函数当前已经做了几件事：

- 接收 `char *buf`（完整以太网帧）和 `int len`；
- 原先只是打印一行日志然后结束。

`buf` 指向**完整以太网帧的起点（ETH 头）**。`net_rx` 里已经判断了以太网类型是 `ETHTYPE_IP` 才调用进来，但 buf 本身并没有"剥去"以太网头——仍然从帧的第一个字节开始。

解析各层协议头用指针强转：
```c
struct eth *eth    = (struct eth *) buf;
struct ip  *iphdr  = (struct ip  *)(eth  + 1);   // 跳过 14 字节以太网头
struct udp *udphdr = (struct udp *)(iphdr + 1);  // 跳过 20 字节 IP 头
```

我们要在"检查完目的 IP"之后补上：检查协议类型、解析 UDP 头、提取各字段、交给端口表层处理。

### 9.2 字节序：网络是大端，RISC-V 是小端

在写代码前必须讲一个第一次写网络代码的人容易栽的坑。

以太网 / IP / UDP 协议规定，**多字节整数（如 dport、源 IP）在报文里以"高字节在前"存放**——这叫"网络字节序"，等价于大端。

但 RISC-V 把多字节整数存内存时，**低字节在前**——小端。

举个例子：端口 7000 = 0x1B58，在报文里两个字节是 0x1B、0x58 先后存放。如果直接把这两个字节当成 `uint16` 在 RISC-V 上读，CPU 会把它解释成 0x581B = 22555——完全是另一个数。

**结论**：从报文读多字节字段之后，必须做字节序转换。`net.h` 里就提供了两个工具：

- `ntohs(x)`：network-to-host short，2 字节字段从网络序转主机序；
- `ntohl(x)`：network-to-host long，4 字节字段从网络序转主机序。

`net_rx` 里读以太网 type 字段时已经用过 `ntohs`，照着写就行。

### 9.3 怎么剥头

没有 `mbufpullhdr`，`arp_rx` 也是直接用指针强转解析的：

```c
struct eth *ineth = (struct eth *) inbuf;
struct arp *inarp = (struct arp *)(ineth + 1);
```

`ip_rx` 照此写法。`struct ip` 大小是 `sizeof(struct ip)` = 20 字节，`struct udp` 是 8 字节，指针做完加法之后正好跳过对应的头，指向下一层起点。

注意 `net.h` 中 UDP 结构体的字段名是 `sport` 和 `dport`（见 `struct udp` 定义），不要写成 `uh_sport` / `uh_dport`。

### 9.4 一个关键细节：buf 所有权的交接

`ip_rx` 这段最容易踩的坑，`buf`（那块 `kalloc` 的内存）**一旦被包装进 `rx_pkt` 并压入队列，它就不再属于 `ip_rx` 了**——后续 `sys_recv` 取出后会负责 `kfree(pkt->buf)` 和 `kfree((char*)pkt)`。

这意味着，调用 `sockrecvudp(...)` 之后，**绝对不能走到后面的 `fail: kfree(buf)`**，否则会 double free。

正确做法是：调完 `sockrecvudp` 立即 `return`，跳过末尾的 `kfree`。

至于"没人监听"或"队列已满"这两种丢弃情况——`sockrecvudp` 接管 `buf` 的所有权之后会**自己负责释放**，`ip_rx` 不需要管。所有权在调用 `sockrecvudp` 那一刻就完全交出去了。

> 这个"队列前释放锁、队列后操作"的套路，我们在任务一第四节解决 `e1000_recv` 死锁时第一次见过——`net_rx` 在 `release` 之后调，原因一样。

### 9.5 代码

找到 `kernel/net.c` 里的 `ip_rx` 函数，在原来 `printf` 那行**之后**，`return`（或末尾）**之前**，插入下面新增的部分：

```c
// kernel/net.c 中的 ip_rx
// 功能：从IP包中提取UDP数据，并根据目的端口号分发到对应的端口队列
// 参数：buf - 指向整个网络帧（以太网帧）的指针
//      len - 整个帧的长度
void
ip_rx(char *buf, int len)
{
  // don't delete this printf; make grade depends on it.
  // static变量：第一次调用时打印一次，后续不再打印（用于验证IP包是否被收到）
  static int seen_ip = 0;
  if(seen_ip == 0)
    printf("ip_rx: received an IP packet\n");
  seen_ip = 1;

  // 指针定位：在缓冲区中定位各层协议头
  struct eth *eth    = (struct eth *) buf;           // 以太网头（14字节）
  struct ip  *iphdr  = (struct ip  *)(eth + 1);      // IP头（跳过14字节以太网头）
  struct udp *udphdr;                                 // UDP头指针（稍后赋值）

  // 检查目的IP地址是否为本机IP
  // ntohl：将网络字节序（大端）转换为主机字节序（小端）
  // local_ip 在 net.h 中定义为 0x0a00020f（10.0.2.15的本机字节序表示）
  if(ntohl(iphdr->ip_dst) != local_ip)
    goto fail;  // 不是发给本机的包，丢弃

  // ==================== [新增] UDP协议派发处理 ====================
  
  // 1) 检查IP包携带的上层协议类型
  // ip_p字段：6=TCP, 17=UDP, 1=ICMP
  // 本lab只处理UDP，其他协议（如ICMP）直接丢弃
  if(iphdr->ip_p != IPPROTO_UDP)  // IPPROTO_UDP = 17
    goto fail;

  // 2) 定位UDP头位置
  // iphdr + 1：指针跳过整个IP头（20字节），指向UDP头
  udphdr = (struct udp *)(iphdr + 1);

  // 3) 从包头中提取关键信息，并进行字节序转换
  // 为什么要转换？网络传输使用大端序，RISC-V使用小端序
  // 不转换会导致端口号/地址被错误解析
  {
    uint16 dport = ntohs(udphdr->dport);  // 目的端口：决定这个包应该交给哪个队列
    uint16 sport = ntohs(udphdr->sport);  // 源端口：回信时需要知道对方的端口
    uint32 sip   = ntohl(iphdr->ip_src);   // 源IP地址：回信时需要知道对方的IP

    // 计算实际数据（payload）在缓冲区中的偏移量和长度
    int payload_off = sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp);
    //                  14(以太网头)    + 20(IP头)        + 8(UDP头)      = 42字节
    
    int payload_len = ntohs(udphdr->ulen) - sizeof(struct udp);
    // udphdr->ulen：UDP报文总长度（UDP头 + payload）
    // 减去UDP头长度(8)得到实际payload长度
    
    // 安全性检查：防止越界访问
    if(payload_len < 0 || payload_off + payload_len > len)
      goto fail;  // 长度异常，丢弃这个包

    // 4) 将数据包交给端口表子系统处理
    // 从这一刻起，buf的所有权转移给sockrecvudp函数
    // sockrecvudp会根据dport找到对应的端口队列：
    //   - 如果端口已被bind且队列未满：将payload信息入队
    //   - 如果端口未被bind或队列已满：sockrecvudp会自己调用kfree释放buf
    sockrecvudp(buf, payload_off, payload_len, sip, sport, dport);
  }

  // 5) 关键：必须立即返回，不能执行下面的fail路径
  // 原因：sockrecvudp已经接管了buf的所有权（可能已入队，可能已释放）
  // 如果继续执行到fail: kfree(buf)，会导致：
  //   - 双重释放（如果sockrecvudp已经释放了buf）
  //   - 释放正在队列中使用的内存（如果buf已入队）
  return;
  // ==================== [新增] 结束 ====================

fail:
  // 只有在以下情况才会执行到这里：
  // 1. 目的IP不是本机
  // 2. 不是UDP协议（如ICMP、TCP等）
  // 3. payload长度异常（越界或负数）
  // 
  // 这些包不需要进一步处理，直接释放内存即可
  kfree(buf);
}
```

`sockrecvudp` 在 `defs.h` 中声明（下一节写完之后加）：

```c
// kernel/defs.h，加在网络相关声明那一段
void sockrecvudp(char *buf, int payload_off, int payload_len,
                 uint32 sip, uint16 sport, uint16 dport);
```

---

## 十、第④段：`sockrecvudp`——把 buf 推到队列里

### 10.1 这个函数要做什么

`ip_rx` 把工作丢给它了。它的责任：

1. 拿表锁；
2. 在 `ports[]` 里找 dport 对应的项；
3. 没找到（用户没 bind 过这个端口）：丢弃，自己 `kfree(buf)`；
4. 找到了，但队列已积累 16 个未读：丢弃，自己 `kfree(buf)`；
5. 否则：`kalloc` 一个 `rx_pkt`，填上 `buf`、`payload_off`、`payload_len`、`raddr`、`rport`，追加到队列尾；
6. 唤醒挂在"这个端口"上的进程；
7. 释放锁。

buf 的所有权约定：**进入这个函数就完全交接出去**——找到队列就入队，失败就自己释放，调用方不需要再管。

### 10.2 唤醒挂在哪里？

不要忘记 `sys_recv` 里队列空时会 `sleep` 在某个地址上，`sockrecvudp` 这边就要在同一个地址上 `wakeup`。

自然的选择是用**端口表项的地址**：`&ports[idx]`。这是全局表里的固定地址，每个端口对应唯一一个地址，不可能重叠。

> **为什么不能用 dport 这个值的地址？** dport 是局部变量，每次进函数都是新的栈帧，地址不同，没法和 `sys_recv` 那边对齐。必须用全局表里的稳定地址。

### 10.3 代码

加到 `net.c` 文件里（`sys_bind` 后面）：

```c
// 给 net.c 的 ip_rx 调的接口：把一份 UDP buf 推到 dport 对应的队列里。
//
// 调用约定：进入本函数后，buf 就不再属于调用方：
//   - 入队成功：buf 存入 rx_pkt，等 sys_recv 来取
//   - 没人 bind / 队列满：本函数自己 kfree(buf)
//
// 参数 sip / sport / dport 全部是主机字节序（调用方已 ntohs/ntohl 过）。
void
sockrecvudp(char *buf, int payload_off, int payload_len,
            uint32 sip, uint16 sport, uint16 dport)
{
  acquire(&ports_lock);

  // 1) 找 dport 对应的表项
  int idx = -1;
  for (int i = 0; i < NPORTS; i++) {
    if (ports[i].used && ports[i].port == dport) {
      idx = i;
      break;
    }
  }

  // 2) 没人 bind 过这个端口：丢
  if (idx < 0) {
    release(&ports_lock);
    kfree(buf);
    return;
  }

  // 3) 队列满（已积累 16 个未读）：丢
  if (ports[idx].count >= 16) {
    release(&ports_lock);
    kfree(buf);
    return;
  }

  // 4) 分配 rx_pkt 节点（kalloc 一个页，足够放这个小结构体）
  struct rx_pkt *pkt = (struct rx_pkt *) kalloc();
  if (!pkt) {
    release(&ports_lock);
    kfree(buf);
    return;
  }
  pkt->buf         = buf;
  pkt->payload_off = payload_off;
  pkt->payload_len = payload_len;
  pkt->raddr       = sip;
  pkt->rport       = sport;
  pkt->next        = 0;

  // 5) 追加到队列尾（FIFO，前出后入）
  if (ports[idx].head == 0) {
    ports[idx].head = pkt;
  } else {
    struct rx_pkt *t = ports[idx].head;
    while (t->next) t = t->next;
    t->next = pkt;
  }
  ports[idx].count++;

  // 6) 唤醒挂在这个端口上的进程
  wakeup(&ports[idx]);

  release(&ports_lock);
}
```

> 注意：`wakeup` 是无条件唤醒挂在 `chan` 上的所有进程，不会"只叫一个"。如果多个 `sys_recv` 同时在等同一个端口，它们会都被唤醒，其中只有一个能拿到这次新来的字节，剩下的重新检查后发现队列还是空——这是为什么 `sys_recv` 里必须用 `while` 而不是 `if`，下一节会讲。

---

## 十一、第⑤段：`sys_recv`

### 11.1 这个调用要做什么

第二节里我们推出来的接口：

```
recv(dport, *src, *sport, buf, maxlen)
```

返回实际拿到的 payload 字节数，出错返回 -1。

具体步骤：

1. 取 5 个参数；
2. 找 dport 对应的表项——没找到（用户没 bind）→ 返回 -1；
3. 队列空 → `sleep` 在这一项上，被唤醒后回到第 3 步重新检查（`while` 不是 `if`）；
4. 取队首 `rx_pkt`；
5. 把源 IP / 源端口 / payload 都通过 `copyout` 拷贝到用户给的地址；
6. 释放 `rx_pkt->buf` 和 `rx_pkt` 本身；
7. 返回实际拷贝的 payload 字节数。

### 11.2 各参数怎么取

5 个参数，类型不一样：

- `dport`（short）→ 用 `argint`，再强转 `uint16`；
- `*src`、`*sport`、`buf` 都是用户地址 → 用 `argaddr`；
- `maxlen`（int）→ 用 `argint`。

### 11.3 关键细节①：`while` 不是 `if`

第四节末尾已经埋过伏笔：`wakeup` 会同时叫醒挂在同一个端口上的所有进程，但新来的字节只有一份。被叫醒之后**不能假定队列一定有东西**——必须重新检查，空了就再睡：

```c
while (ports[idx].head == 0) {
  sleep(&ports[idx], &ports_lock);
}
```

不能写成：

```c
if (ports[idx].head == 0) {
  sleep(&ports[idx], &ports_lock);
}
// ← 醒来后直接往下走，如果队列被别人抢空了就会读到 NULL，然后崩
```

> 这个"sleep 总是配 while"的模式，是 xv6 的内核惯例。`pipe.c` 里读管道的 `piperead` 也是 `while(空) sleep(...)`，可以对照看。

### 11.4 关键细节②：`copyout` 在锁外做

`copyout` 要访问用户页表，可能比较慢，还可能触发其他逻辑（比如 Lab 5 里的 COW）。如果在锁里做，会让 `sockrecvudp`（中断路径）长时间等不到锁，最坏情况死锁。

正确做法：从队列取出 `rx_pkt` 指针之后立即 `release`，然后在锁外做 `copyout`。`rx_pkt` 一旦从队列摘下来，就是当前进程的私有财产，在锁外操作完全安全。

> 这个"摘下来再做慢操作"的套路，我们在任务一第四节解决 `e1000_recv` 死锁时第一次见过——`net_rx` 在 `release` 之后调，原因一样。

### 11.5 代码

加到 `net.c` 文件里（`sockrecvudp` 后面）：

```c
// 系统调用入口：用户态调用 recv() 时进入内核
// 功能：从指定端口的接收队列中取出一个数据包，将其中的源IP、源端口、payload复制到用户空间
// 
// 参数（用户态传入）：
//   dport     - 要接收数据的本地端口号（例如 2000）
//   src       - 用户态指针，内核将源IP地址（4字节）写到这里
//   sport     - 用户态指针，内核将源端口号（2字节）写到这里  
//   buf       - 用户态指针，内核将payload数据写到这里
//   maxlen    - buf 的最大长度（防止写越界）
//
// 返回值：
//   成功：实际复制的 payload 字节数（可能小于 maxlen）
//   失败：-1（端口未 bind、copyout 失败、队列中无数据等）
uint64
sys_recv(void)
{
  int     dport_arg;
  int     maxlen;
  uint64  user_src;        // 用户态地址：int*，用于接收源IP
  uint64  user_sport;      // 用户态地址：short*，用于接收源端口
  uint64  user_buf;        // 用户态地址：char*，用于接收payload

  // 第1步：从系统调用参数寄存器中取出5个参数
  // 参数顺序（由用户态函数签名的参数顺序决定）：
  //   recv(dport, src, sport, buf, maxlen)
  //        0     1    2     3      4
  argint(0, &dport_arg);   // 取第0个参数：目的端口号
  argaddr(1, &user_src);   // 取第1个参数：用户态 src 指针
  argaddr(2, &user_sport); // 取第2个参数：用户态 sport 指针
  argaddr(3, &user_buf);   // 取第3个参数：用户态 buf 指针
  argint(4, &maxlen);      // 取第4个参数：缓冲区最大长度
  uint16 dport = (uint16) dport_arg;  // 端口号在协议中是16位，显式转换

  acquire(&ports_lock);    // 加锁保护端口表（可能被中断路径的 sockrecvudp 并发访问）

  // 第2步：在端口表中查找 dport 对应的表项
  // 为什么要遍历？因为端口号（0-65535）和数组下标（0-15）没有直接对应关系
  int idx = -1;
  for (int i = 0; i < NPORTS; i++) {
    if (ports[i].used && ports[i].port == dport) {
      idx = i;              // 找到了：idx 指向这个端口在数组中的位置
      break;
    }
  }
  if (idx < 0) {
    // 用户没有提前 bind 这个端口，协议栈不会把数据包存到任何队列里
    release(&ports_lock);
    return -1;              // 返回失败
  }

  // 第3步：如果队列为空，进程进入睡眠等待
  // 为什么用 while 而不是 if？
  //   - wakeup() 会唤醒所有等待在同一频道上的进程
  //   - 但新到达的数据包可能只有一个
  //   - 被唤醒的其他进程醒来时队列可能又被取空了
  //   - while 循环会让它们重新检查，空就继续睡
  while (ports[idx].head == 0) {
    sleep(&ports[idx], &ports_lock);
    // sleep() 做了什么：
    //   1. 把当前进程标记为 SLEEPING，挂在 &ports[idx] 这个频道上
    //   2. 临时释放 ports_lock（否则别人无法 wakeup 它）
    //   3. 调度其他进程运行
    //   4. 被 wakeup 唤醒后，重新获取 ports_lock 再返回
  }

  // 第4步：从队列头部取出一个数据包
  struct rx_pkt *pkt = ports[idx].head;  // 取出队首
  ports[idx].head    = pkt->next;          // 队首指针后移（指向下一个包）
  ports[idx].count--;                      // 队列长度减1
  pkt->next          = 0;                  // 断开与原队列的连接（安全）

  release(&ports_lock);    // 关键：在 copyout 之前释放锁
  // 为什么要在锁外 copyout？
  //   - copyout 需要遍历用户页表，可能较慢
  //   - 如果在锁内做，会长时间持有锁，阻塞中断路径的 sockrecvudp
  //   - 包已经从队列中取出，成为当前进程的私有财产，无需锁保护

  // 第5步：将三部分数据复制到用户空间
  uint32 sip   = pkt->raddr;   // 源IP地址（4字节，主机字节序）
  uint16 sport = pkt->rport;   // 源端口号（2字节，主机字节序）

  // 5.1 复制源 IP 地址（4字节）到用户传入的 src 指针
  if (copyout(myproc()->pagetable, user_src,
              (char*)&sip, sizeof(sip)) < 0)
    goto fail;

  // 5.2 复制源端口号（2字节）到用户传入的 sport 指针
  if (copyout(myproc()->pagetable, user_sport,
              (char*)&sport, sizeof(sport)) < 0)
    goto fail;

  // 5.3 复制 payload 数据到用户传入的 buf 指针
  // pkt->buf + pkt->payload_off：payload 在原始缓冲区中的起始位置
  // pkt->payload_len：payload 的实际长度
  int n = pkt->payload_len;
  if (n > maxlen) n = maxlen;    // 用户提供的缓冲区不够大时截断（取 min）
  if (copyout(myproc()->pagetable, user_buf,
              pkt->buf + pkt->payload_off, n) < 0)
    goto fail;

  // 第6步：释放内存并返回成功
  // 注意：pkt 本身（struct rx_pkt）是用 kalloc 分配的
  //      pkt->buf（原始网络帧）也是用 kalloc 分配的
  //      两者都需要释放
  kfree(pkt->buf);        // 释放原始数据缓冲区
  kfree((char*)pkt);      // 释放 rx_pkt 结构体
  return n;               // 返回实际复制的 payload 字节数

fail:
  // copyout 失败时（例如用户传了非法指针），需要清理内存并返回 -1
  // 不能泄漏内存！
  kfree(pkt->buf);
  kfree((char*)pkt);
  return -1;
}
```

最后把 `recv` 系统调用也注册进去——跟 `bind` 一样的四步：`syscall.h` 加编号、`syscall.c` 加 extern 和数组项、`usys.pl` 加 entry、`user/user.h` 加原型：

```c
int recv(int dport, int *src, short *sport, char *buf, int maxlen);
```

---

## 十二、整体串起来：完整接收路径走一遍

所有改动都到位了。现在把所有角色按时间顺序过一遍，让每一段代码都在脑子里落到自己该待的位置。

场景：外部主机 10.0.2.2 给 xv6（10.0.2.15）的 2000 端口发了一个 UDP 包，payload 是 "hello"。

```
时刻 1：用户进程先调 bind(2000)
──────────────────────────────────────
user 程序
  bind(2000)
     ↓ ecall
     ↓
sys_bind:
  argint(0, &port_arg)  → port = 2000
  acquire(ports_lock)
  扫表，没人占 → 找到第一个空闲槽 ports[0]
  ports[0].used  = 1
  ports[0].port  = 2000
  ports[0].count = 0
  ports[0].head  = 0
  release(ports_lock)
  return 0


时刻 2：用户调 recv(2000, &src, &sport, buf, 100)
──────────────────────────────────────
sys_recv:
  取 5 个参数，dport = 2000
  acquire(ports_lock)
  扫表 → 命中 ports[0]
  ports[0].head == 0  → sleep(&ports[0], ports_lock)
                           ↓
                           sleep 内部把 ports_lock
                           临时释放，进程进入 SLEEPING
                           ↓
                       等数据来


时刻 3：网卡收到帧 → 中断 → 协议栈进入 IP 层
──────────────────────────────────────
e1000_intr → e1000_recv（任务一已写好）
  net_rx(cur_buf, cur_len)   ← 把帧交给协议栈

net_rx:
  ntohs(以太网 type) = 0x0800（IP）
  → ip_rx(buf, len)


时刻 4：ip_rx 解析 IP 头 / UDP 头 → 调 sockrecvudp
──────────────────────────────────────
ip_rx:
  eth    = (struct eth *) buf
  iphdr  = (struct ip  *)(eth + 1)
  ntohl(iphdr->ip_dst) == local_ip  ✓
  iphdr->ip_p == IPPROTO_UDP        ✓
  udphdr = (struct udp *)(iphdr + 1)

  dport       = ntohs(udphdr->dport) = 2000
  sport       = ntohs(udphdr->sport) = 12345
  sip         = ntohl(iphdr->ip_src) = 10.0.2.2
  payload_off = sizeof(eth)+sizeof(ip)+sizeof(udp)
  payload_len = ntohs(udphdr->ulen) - sizeof(udp) = 5

  sockrecvudp(buf, payload_off, payload_len, sip, sport, dport=2000)
  return        ← 必须 return！不能走 fail: kfree(buf)


时刻 5：sockrecvudp 入队 + wakeup
──────────────────────────────────────
sockrecvudp:
  acquire(ports_lock)
  扫表 → 命中 ports[0]（port == 2000）
  count(0) < 16  ✓
  pkt = kalloc()
  pkt->buf         = buf
  pkt->payload_off = payload_off
  pkt->payload_len = 5
  pkt->raddr       = sip
  pkt->rport       = sport
  pkt->next        = 0
  ports[0].head = pkt
  ports[0].count = 1
  wakeup(&ports[0])     ← 把睡在这里的 sys_recv 叫醒
  release(ports_lock)


时刻 6：sys_recv 醒来 → copyout → 返回
──────────────────────────────────────
sys_recv:（接时刻 2 的睡眠点继续）
  sleep 返回（ports_lock 已被 sleep 内部重新 acquire）
  while (ports[0].head == 0)  → 这次 head != 0，跳出循环

  pkt = ports[0].head
  ports[0].head  = pkt->next  = 0
  ports[0].count = 0
  release(ports_lock)

  copyout(用户页表, user_src,   &pkt->raddr, 4)    → sip
  copyout(用户页表, user_sport, &pkt->rport, 2)    → sport
  n = min(pkt->payload_len, maxlen) = 5
  copyout(用户页表, user_buf,   pkt->buf + pkt->payload_off, 5) → payload

  kfree(pkt->buf)
  kfree((char*)pkt)
  return 5   ← "hello" 是 5 字节


时刻 7：用户进程恢复执行
──────────────────────────────────────
recv 返回 5。
src   读出来是 10.0.2.2
sport 读出来是 12345
buf   头 5 字节是 "hello"
```

看这条路径和任务二的三段空缺填的是什么角色就一目了然了：

- **sys_bind**（时刻 1）→ 让端口表里有这个端口的项；
- **ip_rx 中 UDP 派发那段**（时刻 4）+ **sockrecvudp**（时刻 5）→ 把字节从协议栈正确地交到端口队列里、唤醒等待者；
- **sys_recv**（时刻 2 + 时刻 6）→ 队列空时睡眠，被唤醒后正确地把字节通过 `copyout` 递到用户。

------

## 十三、运行测试

### 13.1 编译

所有改动保存后：

```bash
cd ~/xv6-labs-2024
make qemu
```

如果编译报错，常见错误类型对应的排查方向：

| 错误信息 | 原因 |
|---|---|
| `undefined reference to sys_bind` 之类 | `syscall.c` 里 `syscalls[]` 没有注册 |
| `undefined reference to bind`（用户端） | `usys.pl` 没加 entry |
| `incompatible pointer types` 涉及强转 | 指针类型不对，对照 `net.h` 里结构体定义检查 |
| panic：`acquire`（锁未初始化断言） | 忘了在 `main.c` 里调 `netinit` |
| 启动后行为乱掉，大量 panic | `syscall.h` 编号撞车了其他系统调用 |

### 13.2 各项测试

> **关键顺序**：必须先启动 `python3 nettest.py grade`，再在 xv6 里运行 `nettest grade`。
>
> 原因：`nettest grade` 的第一个动作就是发送 txone 包；`nettest.py grade` 必须已经在监听 SERVERPORT，才能收到这个包，然后才能进入 ping 反射器循环。如果 python 启动晚了，txone 包已经发完，python 会永远卡在等待 txone 的 `recvfrom` 上，后续 ping0\~3 的回包永远不会来，xv6 侧 `recv()` 就会无限睡眠。

**第一步**——先在宿主机另开一个终端启动外部测试端：

```bash
cd ~/xv6-labs-2024
python3 nettest.py grade
```

**第二步**——等 Python 启动后，再在 xv6 里运行：

```text
$ nettest grade
```

如果一切顺利，xv6 一侧应该输出（这是 lab 官方示例给出的样例）：

```
$ nettest grade
txone: sending one packet
arp_rx: received an ARP packet
ip_rx: received an IP packet
ping0: starting
ping0: OK
ping1: starting
ping1: OK
ping2: starting
ping2: OK
ping3: starting
ping3: OK
dns: starting
DNS arecord for pdos.csail.mit.edu. is 128.52.129.126
dns: OK
```

### 13.3 几个看起来"不对"但其实正常的现象

新手会疑惑自己写错了几个输出现象，提前解释清楚：

**`ip_rx: received an IP packet` 只打印一次**——代码里用了 `static int seen_ip = 0`，只在第一次触发时打印，这是 make grade 脚本依赖的行为，不要改。

**`arp_rx: received an ARP packet` 出现一次**——同样用了 `static int seen_arp = 0`，只打第一次。多次通信只有第一次 ARP，之后直接走 IP，是正常现象。

**`dns` 比 ping 慢**——DNS 走外部真实 DNS 服务器，受 host 网络环境影响。只要最终输出 `dns: OK` 就算 PASS。

### 13.4 用 tcpdump 排查 FAIL

`make qemu` 运行期间会在 lab 目录下生成 `packets.pcap`：

```bash
tcpdump -XXnr packets.pcap | less
```

可以看到 ARP 来回、UDP ping 来回的所有字节。如果某个 `pingN` FAIL，查 pcap 里那一轮发了哪些包、收了哪些应答，对照下表排查：

| pcap 里看到的 | 大概的问题在 |
|---|---|
| 没有 ARP 应答 | 任务一 `e1000_recv` 里的问题（见任务一第四节） |
| ARP 应答 OK，但 host 没收到 UDP 回包 | 发送方（`sys_send` 或 `e1000_transmit`） |
| host 发了 UDP，xv6 没有应答 | 任务二这条链：`ip_rx` UDP 派发 / `sockrecvudp` / `sys_recv` |
| 只能跑完头一两个 pingN 然后卡住 | 队列头指针逻辑出错（`ports[idx].head` 没有正确推进） |

### 13.5 `make grade`

```bash
make grade
```

`txone`、`rxone`、`ping0~3`、`dns` 全部 PASS 就完成了 Lab 6 全部任务。

------

## 十四、总结

整条接收链第一次跑通，用一句话：**任务一搭"网卡 → 内核字节流"，任务二搭"内核字节流 → 用户进程"。** 两段加起来，外部网络的字节就能一路递到用户 buf。

任务二用到的所有核心机制，都是之前 lab 见过的：

| 用到的机制 | 在哪里见过 |
|---|---|
| `argint` / `argaddr` 取系统调用参数 | Lab 2 任务一 trace |
| `copyout` 跨地址空间拷贝 | Lab 2 任务二 sysinfo |
| `sleep` / `wakeup` 协作 | Lab 1 任务二 pingpong（间接）、内核 `pipe.c` 标准用法 |
| 取出指针后释放锁再做慢操作 | Lab 6 任务一 `e1000_recv` |
| 跨文件协作通过 `defs.h` 暴露接口 | 多次 lab 都见过 |

下一步是 **Lab 7（lock 优化）**：per-CPU 内存分配器和 buffer cache 的 hash 桶锁。任务二里我们埋了一个引子——`ports_lock` 是一把全局粗锁，如果端口数量和负载量非常高，它会成为瓶颈。Lab 7 讲的就是怎么把这种粗锁拆细。

完整改动清单：

```
kernel/net.c       新增 struct rx_pkt 定义
                   新增 struct port_entry 定义
                   新增 ports[] 和 ports_lock
                   修改 netinit()：同时初始化 netlock 和 ports_lock
                   新增 sys_bind()
                   新增 sockrecvudp()
                   新增 sys_recv()
                   修改 ip_rx()：补 UDP 派发那段

kernel/main.c      在 #ifdef LAB_NET 块里 pci_init() 之后加 netinit()

kernel/net.h       不改（没有 mbuf，不需要加任何字段）

kernel/defs.h      声明 sockrecvudp

kernel/syscall.h   #define SYS_bind / SYS_recv（视情况还有 send / unbind）
kernel/syscall.c   extern + syscalls[] 项
user/usys.pl       entry("bind"); entry("recv"); …
user/user.h        声明 int bind(int);
                          int recv(int, int*, short*, char*, int); …
```

实际动手写代码时如果发现细节和这里描述的不一样（比如函数在你的源码里被放到了不同位置），以你本地源码的实际情况为准——讲解给出的是结果和顺序，具体字段名以 `net.h` 里的结构体定义为准。
