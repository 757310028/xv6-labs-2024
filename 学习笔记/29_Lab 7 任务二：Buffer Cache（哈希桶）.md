# 29_Lab 7 任务二：Buffer Cache（哈希桶）—— 第一部分

------

## 【章节导读】

**我们已经知道什么：**

（Lab 7 整体概览）已经把任务二的方向链铺到这一步：

第一，初始 `bio.c` 里只有一把全局锁 `bcache.lock`。多核同时跑文件系统访问时，所有 `bget / brelse` 都串在这一把锁上，`acquire` 内部那个 while 循环会让别的 CPU 空转——这是锁竞争，和任务一里 `kmem.lock` 的问题是同一类。

第二，`bcachetest` 把这件事量化出来了，套路和 `kalloctest` 完全一样：跑完打印每把锁的统计，`tot=` 是某把锁累计被自旋等待的次数，初始版本里 `bcache` 那一行是个很大的非零数。

第三，任务二**不能**像任务一那样按 CPU 拆。原因第二十五讲第 7.1 节给过：空闲物理页没有身份，谁拿到都一样；但每个 `buf` 代表一个具体磁盘块，有身份 `(dev, blockno)`，全系统只能有一份副本。按 CPU 拆会让同一个块在不同 CPU 上各存一份，互相看不到对方的修改——这不是慢，是直接错。

第四，所以方向只能是**按块身份哈希分桶**：用 `blockno`（配合 `dev`）算出一个固定的桶号，相同的块永远落进同一个桶，每个桶配自己的锁。不同块的请求落进不同桶，就不再抢同一把锁。

第五，拆完之后会冒出一条"本桶里没有可回收的 buf，要去别的桶拿一个"的路径。这条路径会同时握住两把桶锁——和任务一借页时同时握两把 `kmem` 锁是同一种局面，会带来死锁风险。避免死锁的两种标准手段（固定锁顺序、先放再拿）我们在任务一第二部分已经实践过一次。

**这一章（第一部分）要解决什么问题：**

第二十五讲只把方向说到"按 key 哈希分桶"为止。但这里有一个它**没有点破的结构性障碍**：当前 `bcache` 的"最近最少使用"顺序，不是某个独立字段，而是用**一条横跨全部 30 个 buf 的全局双向链表的位置**来表示的；而且每一次 `brelse` 都要去改这条链表的全局表头 `bcache.head`。只要这条全局链表还在，光"分桶"是拆不开锁的——`brelse` 仍然会撞在同一个全局表头上。

所以第一部分的核心任务是：先把这个障碍**找出来并讲清楚为什么它是根因**，再从"这条链表到底是干什么用的"推出它的替代物，然后据此把新的数据结构、`binit`、哈希函数，以及不涉及"去别的桶拿 buf"的那几条简单路径（`bget` 命中、`brelse`、`bpin/bunpin`）写出来。

"本桶没有可回收 buf → 去别的桶拿 → 同时握两把锁 → 死锁"这一整段，和任务一一样，单独留给第二部分，因为它本身需要一段独立的推导。

**讲解思路：**

先把 `bio.c` 现在长什么样、每个函数在做什么逐一看清，重点盯住 `bget` 和 `brelse` 是怎么用那条全局链表表示"新旧"的——后面所有改动都在这两个函数上。然后回到第二十五讲的总思路，精确指出"链表位置 = 新旧"这个设计本身就是"锁拆不开"的根因。接着问一个问题：这条链表存在的唯一目的是什么？把这个目的拆出来，推出可以用"每个 buf 自带一个时间戳"来代替"链表里的位置"。据此设计新的数据结构，写 `binit`、哈希函数、`bget` 的命中分支、`brelse`、`bpin/bunpin`。最后停在"未命中要找一个可回收 buf"这条分叉的入口，把它交给第二部分。

**学完这一部分我们能做到的：**

能用一句话说清"为什么单是分桶不够、必须先把全局 LRU 链表干掉"；能写出新的 `bcache` 结构定义、`buf` 里新增的时间戳字段、`binit` 的改写、哈希函数、`bget` 命中路径、`brelse` 和 `bpin/bunpin` 的改写。剩下的"未命中找 buf / 跨桶拿 / 死锁"在第二部分接上。

------

## 一、先看清楚我们要改的这个文件

任务二只动一个文件：`kernel/bio.c`。它一共 154 行，结构很简单——一个全局结构 `bcache`，外加 `binit / bget / bread / bwrite / brelse / bpin / bunpin` 七个函数。我们先一个一个看现在是什么样，再讨论改哪里。

### 1.1 全局结构 `bcache`

文件第 26 ~ 34 行：

```c
struct {
  struct spinlock lock;
  struct buf buf[NBUF];

  // Linked list of all buffers, through prev/next.
  // Sorted by how recently the buffer was used.
  // head.next is most recent, head.prev is least.
  struct buf head;
} bcache;
```

这一份结构整台机器只有一个，里面有三样东西，逐个说清：

**第一样：`struct spinlock lock;`** —— 一把自旋锁。它就是第二十五讲里那把"全局粗锁"，保护下面所有跟 buffer cache 有关的共享数据。任务二要打掉的就是它造成的竞争。

**第二样：`struct buf buf[NBUF];`** —— `NBUF` 个缓存槽位。`NBUF` 在 `kernel/param.h` 第 11 行定义：

> 涉及 `kernel/param.h` 的常量：
> - `#define MAXOPBLOCKS 10`
> - `#define NBUF (MAXOPBLOCKS*3)`，所以 `NBUF = 30`。
>
> 含义：整个内核同一时刻最多在内存里缓存 30 个磁盘块。这个数不大，意味着 30 个槽位是要被反复回收复用的——这一点后面"回收"逻辑会反复用到。

每个槽位是一个 `struct buf`。它的定义在 `kernel/buf.h`：

```c
struct buf {
  int valid;   // has data been read from disk?
  int disk;    // does disk "own" buf?
  uint dev;
  uint blockno;
  struct sleeplock lock;
  uint refcnt;
  struct buf *prev; // LRU cache list
  struct buf *next;
  uchar data[BSIZE];
};
```

这里有几个字段，第一次出现，按要求逐个讲清它的作用（先讲作用，后面用到再回头对照）：

- `dev`、`blockno`：这个槽位当前缓存的是哪个设备上的哪一块。这两个合起来就是第二十五讲说的那个"身份"。
- `valid`：这一槽里的 `data` 是不是已经从磁盘读上来了。`0` 表示槽位虽然被认领了但内容还没读，需要去磁盘读一次。
- `refcnt`：当前有多少个地方正在用这个 buf。`refcnt > 0` 表示有人在用，**不能被回收**；`refcnt == 0` 表示没人用，是可回收的候选。
- `prev` / `next`：把所有 buf 串成一条双向链表用的两个指针。注释直接写了 `// LRU cache list`——这条链表就是用来表示"最近最少使用顺序"的。这是本讲的重点对象，1.2 节专门讲。
- `data[BSIZE]`：真正存这一块磁盘内容的地方，`BSIZE` 是一块的字节数。
- `struct sleeplock lock;`：这是**每个 buf 各自一把的睡眠锁**，注意它和外面那把 `bcache.lock`（自旋锁）**不是一回事**。

> ### 这里要主动把两把锁的分工说清楚，否则后面会混
>
> `bio.c` 里出现了两种锁，作用完全不同，先分清：
>
> - **`bcache.lock`（自旋锁，全局一把）**：保护"哪个槽位缓存了哪个块、链表怎么连、refcnt 是多少"这些**管理信息**。任务二全程改的就是它。
> - **`b->lock`（睡眠锁，每个 buf 一把）**：保护**某个 buf 的 `data` 内容本身**。一个进程通过 `bget` 拿到 buf 后，要去磁盘读/写它的 `data`，这期间可能要等磁盘（很慢），所以用的是"睡眠锁"——拿不到就让出 CPU 去睡，而不是原地自旋。它从 `bget` 返回时被持有，一直到 `brelse` 才释放，保证"同一时刻只有一个进程在动这块 buf 的数据"。
>
> **本讲（任务二）从头到尾不碰 `b->lock`。** 它是另一类问题，第二十五讲也明确说过暂不展开。我们只改 `bcache.lock` 这条线。看到 `acquiresleep(&b->lock)` / `releasesleep(&b->lock)` 时，知道那是在管"数据内容"那把锁、和我们要拆的锁无关就行。

**第三样：`struct buf head;`** —— 一个"哨兵"节点。它本身不存任何磁盘块，只是这条双向链表的固定头。注释三行把它的关键约定写死了：

```
// Sorted by how recently the buffer was used.
// head.next is most recent, head.prev is least.
```

也就是：这条链表是**按"最近使用程度"排好序的**。`head.next` 是最近刚用过的，顺着 `next` 走越来越旧，`head.prev` 是最久没用的那个。**记住这个约定，它是 1.2、第二节的全部基础。**

### 1.2 `binit`：开机时把 30 个 buf 串成一条链表

第 36 ~ 53 行：

```c
// 初始化 buffer cache：创建所有缓冲区，并将它们组织成一个以 head 为哨兵的环形双向链表。
// 链表按“最近使用顺序”排列（head.next 是最新的，head.prev 是最旧的），
// 该顺序由后续的 brelse 函数维护（释放时移到链表头部）。
void
binit(void)
{
  struct buf *b;

  // 初始化全局自旋锁，保护 bcache 结构体的所有共享数据（链表、引用计数等）
  initlock(&bcache.lock, "bcache");

  // 将哨兵节点 head 的 prev 和 next 都指向自身，构造一个空的双向循环链表
  bcache.head.prev = &bcache.head;
  bcache.head.next = &bcache.head;

  // 遍历静态分配的 buf 数组（共 NBUF 个缓冲区），逐个插入链表头部
  for(b = bcache.buf; b < bcache.buf+NBUF; b++){
    // 头插法：新节点的 next 指向当前头节点（原 head.next）
    b->next = bcache.head.next;
    // 新节点的 prev 指向哨兵 head
    b->prev = &bcache.head;

    // 初始化每个缓冲区自带的睡眠锁，用于保护该缓冲区的数据内容（data[]）
    // 注意：这个锁与 bcache.lock 不同，它仅用于并发访问同一缓冲区数据时的互斥
    initsleeplock(&b->lock, "buffer");

    // 更新原头节点的 prev 指向新节点（维持双向链接）
    bcache.head.next->prev = b;
    // 将哨兵 head 的 next 指向新节点，完成头部插入
    bcache.head.next = b;
  }
}
```

它做两件事：

1. `initlock(&bcache.lock, "bcache")`：把那把唯一的全局锁初始化，名字叫 `"bcache"`。
2. 中间一段：先把 `head` 自己连成一个空环（`head.next = head.prev = &head`），然后用一个 `for` 循环，把 `buf[0..29]` 一个一个**头插**进这条环形双向链表。每个 buf 顺便 `initsleeplock(&b->lock, "buffer")` 把自己那把睡眠锁也初始化掉。

循环结束后，30 个 buf 全在一条以 `bcache.head` 为哨兵的双向链表上。此刻它们的 `refcnt` 都是 0，谁都没在用。

### 1.3 `bget`：要某个块——本任务的主角之一

第 58 ~ 89 行：

```c
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;

  acquire(&bcache.lock);

  // Is the block already cached?
  for(b = bcache.head.next; b != &bcache.head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // Not cached.
  // Recycle the least recently used (LRU) unused buffer.
  for(b = bcache.head.prev; b != &bcache.head; b = b->prev){
    if(b->refcnt == 0) {
      b->dev = dev;
      b->blockno = blockno;
      b->valid = 0;
      b->refcnt = 1;
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  panic("bget: no buffers");
}
```

`bget(dev, blockno)` 的职责第二十五讲讲过：上层文件系统说"我要 `(dev, blockno)` 这块"，`bget` 负责给它一个对应的 buf。把它拆成三段看：

**第一段：进门就 `acquire(&bcache.lock)`。** 注意——从这里开始，下面**全部**工作都在这一把全局锁里完成。这正是第二十五讲说的"核心工作从头到尾都在同一把锁里"。

**第二段（命中）：从 `head.next` 往后遍历整条链表，看有没有哪个 buf 的 `dev/blockno` 正好等于要的。** 找到就 `refcnt++`（多一个人用它），放掉 `bcache.lock`，`acquiresleep(&b->lock)` 拿这个 buf 的数据锁，返回。这是"缓存命中"——块已经在内存里了。

**第三段（未命中，要回收）：链表里没有这个块，得腾一个槽位出来装它。** 这里就用到了 1.1 节那个排序约定：

```c
for(b = bcache.head.prev; b != &bcache.head; b = b->prev){
  if(b->refcnt == 0) { ... }
}
```

注意遍历方向是 **从 `head.prev` 往回走**。`head.prev` 是"最久没用"的那一端（1.1 节的约定）。从最旧那端往前扫，**碰到的第一个 `refcnt == 0`（没人用）的 buf，就是"最久没被使用、且现在没人占着"的那个**——这就是 LRU（least recently used，最近最少使用）淘汰策略。把它的身份改写成新块的 `(dev, blockno)`，`valid` 置 0（内容还没读），`refcnt` 置 1，返回。

如果整条链表扫完都没有 `refcnt == 0` 的——30 个槽位全被占着——`panic("bget: no buffers")` 直接崩。

> ### 这里要主动指出一件对任务二极其关键的事
>
> **LRU 这个"最久没用"的判断，完全是靠"buf 在这条全局链表里的位置"实现的。**
>
> `bget` 自己没有任何"时间"信息。它能挑出最旧的那个，唯一的依据就是"链表是按新旧排好序的，所以从 `head.prev` 那端扫第一个空闲的就是最旧的空闲块"。
>
> 那么链表是怎么一直保持"按新旧排序"的？答案在下面的 `brelse`。记住这个问题，第二节要用。

### 1.4 `bread` / `bwrite`：在 `bget` 外面包一层

第 92 ~ 112 行：

```c
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}
```

`bread` 就是 `bget` 加一步：拿到 buf 后，如果 `valid == 0`（槽位是新认领的、内容还没读），就 `virtio_disk_rw(b, 0)` 去磁盘把内容读进 `b->data`，然后把 `valid` 置 1。`bwrite` 是把 buf 内容写回磁盘。

**这两个函数任务二一行都不用改**——它们没碰 `bcache.lock`，只调 `bget` 和磁盘读写。列在这里只是为了让 `bio.c` 的全貌完整，不要在它们身上花时间。

### 1.5 `brelse`：用完还回去——本任务的另一个主角

第 116 ~ 137 行：

```c
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  acquire(&bcache.lock);
  b->refcnt--;
  if (b->refcnt == 0) {
    // no one is waiting for it.
    b->next->prev = b->prev;
    b->prev->next = b->next;
    b->next = bcache.head.next;
    b->prev = &bcache.head;
    bcache.head.next->prev = b;
    bcache.head.next = b;
  }

  release(&bcache.lock);
}
```

上层用完一个 buf，调 `brelse(b)` 还回去。拆开看：

1. `releasesleep(&b->lock)`：放掉那把"数据内容"睡眠锁（和我们要拆的锁无关，跳过）。
2. `acquire(&bcache.lock)`：拿全局锁。
3. `b->refcnt--`：用的人少一个。
4. **如果减到 0（没人用了），执行那 6 行链表操作**：先把 `b` 从当前位置摘下来（`b->next->prev = b->prev; b->prev->next = b->next;`），再把它插到 `bcache.head.next`，也就是**链表最前面、"最近刚用过"的那一端**。
5. `release(&bcache.lock)`。

> ### 把 1.3 留的那个问题在这里收掉
>
> 1.3 问过：`bget` 凭什么从 `head.prev` 端扫到的就是最旧的？现在答案完整了：
>
> **`brelse` 每次释放一个 buf，都把它移到链表最前端（最新端）。** 于是越靠前的越是最近用过的，越靠后的越久没动过。这条"按新旧排序"的不变式，就是靠 `brelse` 每次都做这个"摘下来、插到 head 后面"维持的。`bget` 的 LRU 淘汰能成立，完全建立在 `brelse` 持续维护这条全局有序链表之上。

### 1.6 `bpin` / `bunpin`

第 139 ~ 151 行：

```c
void
bpin(struct buf *b) {
  acquire(&bcache.lock);
  b->refcnt++;
  release(&bcache.lock);
}

void
bunpin(struct buf *b) {
  acquire(&bcache.lock);
  b->refcnt--;
  release(&bcache.lock);
}
```

这两个很短：在全局锁里把某个 buf 的 `refcnt` 加一 / 减一（文件系统日志层会用它，把某些 buf 暂时"钉住"不让被回收）。它们也抢 `bcache.lock`，所以任务二里这把锁一旦拆开，这两处也要跟着改——但改法极简单（只是换成对应的桶锁），1.7 之后到第四节会一起处理。

### 1.7 现状小结

把上面拼起来，整个 `bio.c` 的形态是：

```
全局: struct bcache { 一把 lock + buf[30] + 一个 head 哨兵 }   ← 整机一份

binit  : 30 个 buf 串成一条以 head 为哨兵的双向链表

bget   : acquire(bcache.lock)
           ├─ 命中: 顺链表找到 (dev,blockno) → refcnt++ → 返回
           └─ 未命中: 从 head.prev(最旧端)往回扫第一个 refcnt==0 → 改写身份 → 返回
         release(bcache.lock)

brelse : acquire(bcache.lock)
           refcnt-- ; 若到 0 → 把 b 摘下、插到 head 最前(最新端)
         release(bcache.lock)

bpin/bunpin: acquire(bcache.lock) ; refcnt±1 ; release
```

只有一份共享数据、只有一把锁，所有 CPU 的 `bget / brelse` 都得抢它——这就是任务二要打掉的形态。

------

## 二、找出"锁拆不开"的真正原因

第二十五讲给的总思路是：要降竞争，就把"一份共享数据 + 一把锁"拆成多份。任务一里这一步很顺——`kmem.freelist` 直接按 CPU 拆 8 份就完事了。任务二我们也想照做：按 `blockno` 哈希成若干个桶，每桶一把锁。

但在动手之前，必须先精确回答一个问题：**`bcache` 这"一份共享数据"到底是什么？** 看 1.7 的小结，它其实是**两样**绑在一起的东西：

- **(A) 30 个 buf 槽位本身**——每个槽位的 `dev/blockno/valid/refcnt/data`；
- **(B) 把这 30 个槽位按"最近使用顺序"串起来的那条全局双向链表**——`bcache.head` 加每个 buf 的 `prev/next`。

现在做一个思想实验：假设我们**只**对 (A) 分桶——`blockno` 哈希到某个桶，按桶号决定这个块归哪个桶管，每个桶一把锁。`bget` 的命中查找确实被拆开了：要 `(dev=1, blockno=10)` 的去锁桶 X，要 `(dev=1, blockno=999)` 的去锁桶 Y，两个不同的块不再抢同一把锁。看起来成了。

问题出在 (B) 上。回头看 1.5 的 `brelse`：每一次 `refcnt` 减到 0，它都要执行那 6 行——把 buf 摘下来，**插到 `bcache.head.next`**。这一步动的是 `bcache.head` 这个**全局唯一的哨兵节点**。

把两个不相干的块放一起看：

- CPU 0 用完 `blockno=10`，`brelse` 要改 `bcache.head` 的指针；
- CPU 1 用完 `blockno=999`，`brelse` 也要改 `bcache.head` 的指针。

这两个块在身份上毫不相干、哈希到的桶也不同，但它们的 `brelse` **都要写同一个 `bcache.head`**。只要这条"全局按新旧排序的链表"还在，`brelse` 就必然要一把能覆盖这个全局表头的锁——分桶分得再细都没用，`brelse` 这一步永远绕不开那个全局节点。

**所以根因不是"锁没拆"，而是：那条用来表示 LRU 顺序的全局双向链表，本身就是一个全局共享结构；只要它在，就一定要有一把全局锁去保护对 `bcache.head` 的修改。** 第二十五讲说"按 key 哈希分桶"，是对的方向，但它没点破：**在分桶之前，必须先把这条全局链表拆掉/换掉，否则桶锁是空谈。**

这就是第一部分要解决的第一个、也是最关键的一个问题。

------

## 三、用什么代替这条全局链表

要换掉它，先得问清楚：**这条全局链表，到底为什么存在？它提供的唯一不可少的能力是什么？**

把 1.3、1.5 连起来看，答案非常明确，只有一条：

> 它的唯一作用，是让 `bget` 在未命中、需要回收一个槽位时，能找出**"当前没人用（refcnt==0）、且最久没被使用"**的那个 buf。

链表是用一种**间接**的方式提供这个能力的：它把"新旧"编码成"在链表里的位置"——`brelse` 把刚用完的挪到最前，于是位置越靠后 = 越旧；`bget` 从最后往前扫第一个空闲的，就拿到了最旧的空闲块。

既然唯一需要的就是"挑出 refcnt==0 里最旧的那个"，那我们换一个**直接**的表示法：

> **不用"在链表里的位置"表示新旧，而是给每个 buf 直接记一个数字：它最后一次被用完是什么时候。** 回收时不再依赖链表顺序，而是把候选的 buf 扫一遍，挑其中 `refcnt==0` 且这个数字最小（最久远）的那个。

这个"数字"需要满足一个条件：**越晚发生的事，数字越大**，这样"最小 = 最旧"才成立。内核里现成就有这样一个东西——全局节拍计数 `ticks`。

> 涉及 `kernel/trap.c` 里已经存在的全局变量 `ticks`：
> - 定义：`uint ticks;`（trap.c 第 10 行），配一把 `tickslock`。
> - 含义：每来一次定时器中断，时钟中断处理里就把 `ticks` 加 1。所以它是一个**只增不减**的计数器，可以拿来当一个粗粒度的"逻辑时间"。
> - 用法：在 `bio.c` 里加一行 `extern uint ticks;` 就能读它。我们只用它的"越往后值越大"这个性质，给每个 buf 盖一个"最后使用时间戳"。

这样一来：

- "新旧"从"一条横跨所有 buf 的全局链表里的位置"，变成"**每个 buf 自己的一个字段**"。
- `brelse` 不再需要把 buf 摘下来插到 `bcache.head`——它只要把当前 buf 自己那个时间戳字段更新成 `ticks` 就行。**它再也不碰任何全局节点。**
- `bget` 未命中要回收时，不再依赖一条全局有序链表，而是在候选范围内自己比时间戳挑最小的。

`brelse` 一旦不碰全局结构，第二节那个根因就消失了：现在每个块的 `brelse` 只动它自己那个 buf 的字段、和它所在桶的锁。桶与桶之间互不相干，锁就**真正**能按桶拆开了。

> ### 这里要主动澄清一个会被追问的点
>
> 有人会问：把全局链表拆掉，那 `bget` 命中查找时"遍历找 `(dev,blockno)`"怎么办？还要不要链表？
>
> 要，但**降级**：我们仍然给**每个桶**保留一条小链表，但这条小链表的含义变了——它**只表示"这个桶里当前有哪几个 buf"**，是一个集合，**不再承担"按全局新旧排序"这个职责**。排序职责已经被那个时间戳字段接管了。所以这条桶内链表怎么插、插哪头都无所谓，不需要每次 `brelse` 去维护顺序。一个全局有序链表（必须全局锁）就这样降级成了若干条"无所谓顺序的桶内集合链表"（各自一把桶锁）。

------

## 四、据此设计新的数据结构和简单路径

方向定了，开始落到代码。这一节只写**不涉及"跨桶拿 buf"**的部分：新结构、`buf` 加字段、`binit`、哈希函数、`bget` 命中分支、`brelse`、`bpin/bunpin`。未命中要回收 / 跨桶 / 死锁，第二部分接。

### 4.1 给 `buf` 加一个时间戳字段

改 `kernel/buf.h`，在 `struct buf` 里加一个字段：

```c
struct buf {
  int valid;
  int disk;
  uint dev;
  uint blockno;
  struct sleeplock lock;
  uint refcnt;
  uint lastuse;     // ← 新增：最后一次 refcnt 归 0 的时刻（取自 ticks）
  struct buf *prev;
  struct buf *next;
  uchar data[BSIZE];
};
```

> **为什么加在 `buf.h` 不加在 `bio.c`？** 因为这是 `struct buf` 本身的一个属性（这个 buf 多久没用了），跟着结构体走最自然；而且 `buf.h` 是 `struct buf` 的唯一定义处，别处都 `#include` 它，加在这里所有引用 `struct buf` 的地方自动可见。`prev/next` 我们先保留——3 节末尾说过，桶内还要一条"集合链表"，继续用 `prev/next` 串，是改动量最小的做法。

`lastuse` 的语义钉死：**只在 `brelse` 里、`refcnt` 减到 0 的那一刻，被赋成当时的 `ticks`。** 值越小代表越久没用。

### 4.2 `bio.c` 里的桶数、哈希函数

在 `bio.c` 顶部（`#include` 之后）加：

```c
#define NBUCKET 13
#define HASH(blockno) ((blockno) % NBUCKET)
```

**桶数为什么取 13？** 两个原因，都要讲清：

1. 它要比"同时活跃的块数"小，但又不能太小，否则每桶分到的块太多、桶内还是挤。`NBUF` 是 30，取一个十几的数，平均每桶两三个块，规模合适。
2. **取质数。** 哈希函数是 `blockno % NBUCKET`。文件系统访问的 `blockno` 经常是**有规律、成等差**的（一个文件的数据块往往是连续或按固定步长的编号）。如果桶数是 8、16 这种 2 的幂，`blockno % 8` 实际只取决于 `blockno` 的低 3 位，规律性的 `blockno` 很容易全挤进同一个桶。取质数 13 能把这种规律性打散，让块尽量均匀落到各桶。这不是随便选的，是为了让"分桶"真的能分散竞争。

`HASH(blockno)` 把任意块号映射到 `0 .. NBUCKET-1`，**同一个 `blockno` 永远算出同一个桶号**——这正是第二十五讲要求的"相同的块不管哪个 CPU 要，都落同一个桶，找到同一份缓存"。

### 4.3 新的 `bcache` 结构

把第 26 ~ 34 行的结构改成：

```c
struct {
  struct buf buf[NBUF];

  struct spinlock lock[NBUCKET];   // 每个桶一把锁
  struct buf head[NBUCKET];        // 每个桶一条链表的哨兵头
} bcache;
```

和原来对比，改动是：

| 原来 | 现在 | 为什么 |
| --- | --- | --- |
| `struct spinlock lock;`（1 把） | `struct spinlock lock[NBUCKET];`（13 把） | 每桶独立一把锁，不同桶互不抢——这就是"拆锁"本身 |
| `struct buf head;`（1 个全局哨兵） | `struct buf head[NBUCKET];`（每桶 1 个哨兵） | 全局有序链表降级成 13 条"桶内集合链表"，每桶一个表头 |
| `struct buf buf[NBUF];` | 不变 | 30 个槽位还是那 30 个，只是改成"分布到各桶里" |

`buf[NBUF]` 这个数组本身保留不动（30 个槽位实体还在原地），变化的只是"它们挂在哪条桶链表上"。

> ### 这里要主动说明一个"先不引入"的决定
>
> 第二十五讲提到过：跨桶拿 buf 时会同时握两把桶锁，有死锁风险，要靠"固定锁顺序"或"先放再拿"来避免。处理这件事通常还要再引入一个用于给"跨桶"这件事定序的机制。
>
> 但按讲解要求——**一次只引入一个新概念，且引入前先讲清为什么需要它**——那个机制现在还没有"为什么需要"的完整铺垫（铺垫要靠第二部分把死锁场景推出来）。所以第一部分的结构里**故意不放它**，免得出现一个没解释清楚就摆在那的字段。第二部分推完死锁后，再决定加什么、并把它讲透。第一部分的结构就到上面这三样为止，每一样都已经解释充分。

### 4.4 `binit`：初始化 13 把锁，把 30 个 buf 摊到各桶

```c
void
binit(void)
{
  struct buf *b;

  for(int i = 0; i < NBUCKET; i++){
    initlock(&bcache.lock[i], "bcache");
    bcache.head[i].prev = &bcache.head[i];
    bcache.head[i].next = &bcache.head[i];
  }

  for(int i = 0; i < NBUF; i++){
    b = &bcache.buf[i];
    initsleeplock(&b->lock, "buffer");
    b->lastuse = 0;
    int h = i % NBUCKET;
    b->next = bcache.head[h].next;
    b->prev = &bcache.head[h];
    bcache.head[h].next->prev = b;
    bcache.head[h].next = b;
  }
}
```

逐点说清，不跳：

**第一个循环：13 把锁逐一 `initlock`，13 个桶头各自连成空环。** 这和任务一里"`kmem` 扩成 NCPU 份后，每把锁都必须 `initlock` 一次"是同一条规矩——没初始化的锁拿去 `acquire`，行为未定义。

**所有锁名字都用 `"bcache"`。** 这是硬要求，和任务一里所有 `kmem` 锁都叫 `"kmem"` 同理：评分脚本靠这个名字前缀识别"这一族锁是不是我要看的"。叫不叫同名不影响评分，所以全叫 `"bcache"` 是最短的合规写法。

**第二个循环：把 30 个 buf 用 `i % NBUCKET` 摊到 13 个桶里。** 每个 buf 先 `initsleeplock` 初始化它那把数据睡眠锁，`lastuse` 置 0，再头插进 `bcache.head[i % NBUCKET]` 这条桶链表。

> ### 这里要主动对比任务一，澄清一个设计差异
>
> 任务一的 `kinit` 是把**所有**初始空闲页都丢进 `kmem[0]`，靠后面"借页"再分出去。这里我们却把 30 个 buf **均摊**到各桶（`i % NBUCKET`），而不是全塞进 `head[0]`。
>
> 为什么不照搬任务一？因为目标不同。任务一允许"借页慢路径偶尔走"，`tot` 不必严格为 0。任务二的 `test0` 判定是"并发读小文件时 `bcache` 锁竞争增量必须 < 500"——如果一开始所有 buf 都堆在桶 0，那么哈希到其它 12 个桶的块第一次访问时，桶里一个 buf 都没有，**立刻就被迫走"跨桶拿"的慢路径**，跨桶要同时抢锁，竞争数会被这条慢路径顶上去。一开始就把 buf 摊匀，能让绝大多数访问在自己桶里就地命中或就地回收，跨桶变成罕见事件——这正是 `test0` 想要的。这个差异是从"两个测试的判定标准不同"推出来的，不是随手选的。

### 4.5 `bget` 的命中分支

`bget` 拆成"命中"和"未命中要回收"两条路。第一部分只写命中这条简单的；未命中留给第二部分。

```c
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;
  int h = HASH(blockno);

  acquire(&bcache.lock[h]);

  // 命中：只在自己这个桶里找
  for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.lock[h]);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // 未命中：要找一个可回收的 buf（本桶找不到就得去别的桶拿）
  // —— 这一段留到第二部分 ——

  release(&bcache.lock[h]);   // 占位，第二部分会重写这一段
  panic("bget: TODO part 2");
}
```

和原 `bget`（1.3）逐处对照，改动只有这些：

1. **进门先 `int h = HASH(blockno);` 算出桶号**，然后 `acquire(&bcache.lock[h])`——锁的是这个块所属的那一个桶，不再是全局唯一锁。
2. **命中查找只遍历 `bcache.head[h]` 这一条桶链表**，不再遍历全部 30 个。能这样缩小范围，正是因为"相同 `blockno` 永远落同一桶"——要找的块如果被缓存了，一定在 `h` 这个桶里，别的桶不用看。
3. 命中后 `refcnt++`、`release(&bcache.lock[h])`、`acquiresleep(&b->lock)`、返回——结构和原来完全一样，只是锁从 `bcache.lock` 换成了 `bcache.lock[h]`。

**到这一步，命中这条最常见的路径已经完全不抢全局锁了**：不同块哈希到不同桶，各锁各的桶。`test0` 那种"并发读各自的小文件"，绝大多数是命中，竞争自然就下去了。

未命中那段先用 `panic` 占位——这不是最终代码，只是把第一部分的边界标出来，第二部分会把这段重写成"本桶找 `refcnt==0` 的、按 `lastuse` 挑最旧的；本桶没有就去别的桶拿"。

### 4.6 `brelse`：不再维护全局顺序，只盖时间戳

这是第二节那个"根因"被真正消掉的地方。改后：

```c
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  int h = HASH(b->blockno);
  acquire(&bcache.lock[h]);
  b->refcnt--;
  if (b->refcnt == 0) {
    b->lastuse = ticks;     // ← 只盖一个时间戳，不再摘链表、不再碰任何全局节点
  }
  release(&bcache.lock[h]);
}
```

和原 `brelse`（1.5）逐处对照：

1. `releasesleep(&b->lock)` 不变（数据睡眠锁，和我们无关）。
2. 锁从 `acquire(&bcache.lock)` 换成 `acquire(&bcache.lock[HASH(b->blockno)])`——`b` 属于哪个桶，就锁哪个桶。`b->blockno` 此刻还是有效的（`refcnt` 还没影响它），所以能正确算出桶号。
3. **原来那 6 行链表摘除+头插，整段删掉**，换成一行 `b->lastuse = ticks;`。这一步只写 `b` 自己的字段，再也不碰 `bcache.head`。

> ### 把第二节的根因正式收掉
>
> 第二节说过：根因是"`brelse` 每次都要改全局唯一的 `bcache.head`"。现在 `brelse` 里那段动 `bcache.head` 的代码已经不存在了——它只更新当前 buf 自己的 `lastuse`，只动当前桶那把锁。**两个不相干的块，`brelse` 时锁的是各自的桶，彼此不再相干。** 第二节那个"分桶也绕不开全局表头"的死结，到这里被解开了。`bget` 未命中时怎么靠 `lastuse` 找最旧的，是第二部分的事，但"锁能拆开"这件事，靠这一步已经成立。

### 4.7 `bpin` / `bunpin`

跟着把这两个改了，改法和 `brelse` 一样——把全局锁换成 `b` 所属桶的锁：

```c
void
bpin(struct buf *b) {
  int h = HASH(b->blockno);
  acquire(&bcache.lock[h]);
  b->refcnt++;
  release(&bcache.lock[h]);
}

void
bunpin(struct buf *b) {
  int h = HASH(b->blockno);
  acquire(&bcache.lock[h]);
  b->refcnt--;
  release(&bcache.lock[h]);
}
```

逻辑（`refcnt` 加一/减一）一个字没动，只是把那把全局 `bcache.lock` 换成了 `b` 所在桶的 `bcache.lock[h]`。这两个函数不涉及查找、不涉及回收，所以到这就彻底改完了，第二部分不会再回来动它们。

------

## 第一部分到此为止：当前状态与交接

把第一部分做完的事和留下的事，明确列清楚。

**已经完成（不涉及跨桶的全部）：**

```
buf.h   : struct buf 加 uint lastuse;
bio.c   :
  #define NBUCKET 13 / HASH()
  bcache  : 1 把全局锁 → lock[13] ；1 个全局 head → head[13] ；buf[30] 不变
  binit   : 13 把锁各自 initlock ；30 个 buf 用 i%13 均摊进各桶
  bget    : 算桶号 h → acquire(lock[h]) → 只在本桶链表找命中 → 命中即返回
  brelse  : acquire(lock[HASH]) → refcnt-- → 归 0 只写 b->lastuse → release
  bpin/bunpin : 全局锁换成 HASH 桶锁，逻辑不变
```

第二节那个"全局链表 = 锁拆不开的根因"已经被 4.6 的 `brelse` 改写正式解除：`brelse` 不再碰任何全局节点，命中路径也只锁单个桶。`test0` 那种以命中为主的并发负载，竞争已经被分散掉了。

**刻意留给第二部分的，只有一处：**

`bget` 在 4.5 里 `// 未命中` 那一段，现在是一行占位 `panic`。第二部分要把它替换成完整的回收逻辑，需要回答的问题已经能精确列出来：

```
Q1 本桶里有 refcnt==0 的 buf 时，挑哪一个？
    → 用 4.1 的 lastuse：在 refcnt==0 的里挑 lastuse 最小（最旧）的
Q2 本桶里一个 refcnt==0 的都没有时怎么办？
    → 必须去别的桶拿一个空闲 buf 过来（这就引出"跨桶"）
Q3 跨桶时同时握"本桶锁 + 别桶锁"两把锁
    → 和任务一借页同型，会形成死锁，要定序或先放再拿
Q4 两个 CPU 同时未命中、要的还是同一个块时，会不会各回收一个槽位、
   导致同一个块在系统里出现两份？
    → 跨桶路径里必须重新检查一次"是不是已经被别人缓存了"
```

`Q1` 的判据（比 `lastuse`）第一部分已经备好，`Q2/Q3/Q4` 是第二部分的主体——它和任务一第二部分"借页 + 死锁推演"是同一套骨架在另一种数据形态上的落地。`bget` 未命中分支补完后，再给出整份可编译的 `bio.c`、Makefile 说明（`bcachetest` 已在 `lock` 分支的 Makefile 里，无需改动，第二部分会带原因说明）、以及在 `lock` 分支上跑 `bcachetest` 看 `test0` / `test1` 通过的完整步骤。
