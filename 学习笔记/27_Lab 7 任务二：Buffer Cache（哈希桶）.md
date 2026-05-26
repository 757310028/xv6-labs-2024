# 27_Lab 7 任务二：Buffer Cache（哈希桶）—— 第一部分

------

## 【章节导读】

**我们已经知道什么：**

第二十五讲（Lab 7 整体概览）已经把任务二的方向链铺到这一步：

第一，初始 `bio.c` 里只有一把全局锁 `bcache.lock`。多核同时跑文件系统访问时，所有 `bget / brelse` 都串在这一把锁上，`acquire` 内部那个 while 循环会让别的 CPU 空转——这是锁竞争，和任务一里 `kmem.lock` 的问题是同一类。

第二，`bcachetest` 把这件事量化出来了，套路和 `kalloctest` 完全一样：跑完打印每把锁的统计，`tot=` 是某把锁累计被自旋等待的次数，初始版本里 `bcache` 那一行是个很大的非零数。

第三，任务二**不能**像任务一那样按 CPU 拆。原因第二十五讲第 7.1 节给过：空闲物理页没有身份，谁拿到都一样；但每个 `buf` 代表一个具体磁盘块，有身份 `(dev, blockno)`，全系统只能有一份副本。按 CPU 拆会让同一个块在不同 CPU 上各存一份，互相看不到对方的修改——这不是慢，是直接错。

第四，所以方向只能是**按块身份哈希分桶**：用 `blockno`（磁盘块的编号，配合 `dev`）算出一个固定的桶号，相同的块永远落进同一个桶，每个桶配自己的锁。这样一个块在全系统只有一份缓存（同 `blockno` 同桶），同时把"所有 CPU 抢一把"的竞争分摊到十几把桶锁上（不同 `blockno` 大多落不同桶；这里说"大多"而不是"全部"，原因放到 4.2 节展开）。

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
void
binit(void)
{
  struct buf *b;

  initlock(&bcache.lock, "bcache");

  // Create linked list of buffers
  bcache.head.prev = &bcache.head;
  bcache.head.next = &bcache.head;
  for(b = bcache.buf; b < bcache.buf+NBUF; b++){
    b->next = bcache.head.next;
    b->prev = &bcache.head;
    initsleeplock(&b->lock, "buffer");
    bcache.head.next->prev = b;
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

> ### 这里要主动澄清一个容易犯迷糊的点：哈希桶**并没有**让"任意两个块都不抢锁"
>
> 看一眼实际数量就清楚了。xv6 的文件系统大小 `FSSIZE = 2000`（`param.h` 第 12 行），意思是 `blockno` 取值范围 0..1999；而我们只开 13 个桶。把 2000 个 `blockno` 塞进 13 个桶，按抽屉原理，**必然**有一大堆 `blockno` 挤进同一个桶——平均每桶承担 `2000 / 13 ≈ 154` 个不同的 `blockno`。所以下面这种情况会发生，而且很常见：
>
> ```
> blockno=10  ──►  HASH=10  ──┐
> blockno=23  ──►  HASH=10  ──┼──► 桶 10 [lock₁₀]   ← 这几个 blockno 共用 lock₁₀
> blockno=36  ──►  HASH=10  ──┘
> ```
>
> "两个块共享一把锁"读着像是退步了，但这**不矛盾**——哈希桶给的本来就是**两件强度不同的保证**，要分开看：
>
> - **正确性保证（必然成立）：** 同一个 `blockno` 永远落同一个桶 → 一个块在全系统只有一份缓存。任务二**不能**按 CPU 拆，根因正是按 CPU 拆做不到这条；按 `blockno` 哈希做到了。这是哈希桶必须满足的**硬条件**。
> - **性能改进（概率成立）：** 不同 `blockno` 大多落不同桶。改造前任意两个并发 `bget` **100%** 撞同一把全局锁；改造后只有"两个 `blockno` 恰好哈希到同一个桶"时才撞——概率大致 `1/13`。竞争频率从"每次必撞"压到"大约十几次里撞一次"，这就够 `test0` 的判据（增量 < 500）通过了。
>
> 换句话说，哈希桶的目标不是"消灭竞争"，而是"**把锁竞争从必然事件稀释成小概率事件**"。第二十五讲那句"按 key 哈希分桶"只点了正确性这一面；性能这一面就是这里这条概率结论。
>
> 顺便把两个"看起来更彻底"的替代方案排除掉，能进一步看清桶法的位置：
>
> - **每个 `blockno` 一把锁。** `blockno` 类型是 `uint`，可能值远多于 2000；要为每个可能值预开一把锁不现实。即便只为 0..1999 开 2000 把锁，buffer cache 同时也只缓存 `NBUF = 30` 个块，剩下 1970 把锁永远闲着——为绝大多数不会同时存在的对象养着一把锁，没意义。
> - **每把锁绑一个具体的 buf（一共 30 把）。** `bget(blockno=42)` 进来时**不知道** 42 在哪个 buf 里，必须先扫一遍 30 个 buf 找 `dev/blockno` 匹配。这次扫描期间用哪把锁保护？没有答案就只能再加一把"扫描期间的总锁"——退回单把全局锁的原状。
>
> 哈希桶刚好落在这两个极端之间：桶数 13 略小于 `NBUF = 30`，每桶平均挂 2~3 个 buf。**搜索范围被切到桶内**（命中查找快，只看本桶那两三个 buf），**锁数也分散得够**（13 把锁，竞争不再集中在一把上）。这条折中位置就是上面"为什么取 13"的真正含义——不只是"个数合适、是质数"，更是"把命中查找的范围、和锁的数量同时安排在合适量级"。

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

------

# 第二部分

第一部分停在 `bget` 的未命中分支：那里现在是一行占位 `panic("bget: TODO part 2")`。第一部分末尾已经把这一段要回答的四个问题精确列了出来（Q1～Q4）。这一部分就把这四个问题逐个落到代码上，然后给出完整可编译的 `bio.c`、`buf.h` 改动，以及在 `lock` 分支上跑测试验证的全部步骤。

**讲解思路：** 先把 Q1（本桶里有空闲 buf）这条最简单、不跨桶的路径写掉。再说明 Q2——本桶一个空闲都没有时，为什么**必须**跨桶。然后写出"最直观的跨桶第一版"，用一个具体的双 CPU 时间线把死锁推演出来（和任务一第二部分同样的手法）。死锁推完，回到第二十五讲 §8.2 给的两种避免手段，挑出适合这里的那一种（固定锁顺序），讲清为什么这里用它、而不是任务一用的"先放再拿"。修好死锁后，会暴露出 Q4 这个**任务二独有**的新问题——重复缓存，再推出它的解法（重新检查）。最后给完整代码、`ticks` 不加锁的精确说明，以及如何运行验证。

------

## 五、把未命中分支要做的事精确写出来

回到第一部分 4.5 节，`bget` 现在的状态是：

```c
acquire(&bcache.lock[h]);

// 命中：在本桶找 (dev,blockno)，找到就 refcnt++ 返回
for(...) { ... }

// 未命中：从这里开始是第二部分要写的
release(&bcache.lock[h]);
panic("bget: TODO part 2");
```

我们手里现在的确定状态是：

- 已经算出 `h = HASH(blockno)`；
- 已经 `acquire(&bcache.lock[h])`；
- 已经在桶 `h` 里**确认这个块没有被缓存**（命中查找走完了，没返回）。

接下来想要的最终结果是：让 `b` 指向一个**可用的 buf 槽位**，这个槽位的身份被改写成 `(dev, blockno)`、`valid=0`、`refcnt=1`，然后返回它；如果整个系统里一个空闲槽位都没有，才 `panic`。

"找一个可用槽位"这件事，第一部分已经把它拆成了四个问题。这里再确认一遍，并标注每个问题的答案现在处于什么状态：

```
Q1 本桶 h 里有 refcnt==0 的 buf 时，挑哪个？
   → 判据第一部分已备好：在 refcnt==0 的里挑 lastuse 最小（最久没用）的
   → 这条路径不跨桶，最简单，第六节直接写

Q2 本桶 h 里一个 refcnt==0 的都没有？
   → 必须去别的桶拿一个空闲 buf 过来。第七节论证"为什么只能这样"

Q3 跨桶时会同时握"桶 h 的锁 + 桶 j 的锁"两把锁
   → 和任务一借页同型，会死锁。第八、九、十节推演并修复

Q4 放掉 lock[h] 的那一瞬间，别的 CPU 可能把同一个块缓存进了桶 h
   → buf 有身份，重复就是数据不一致。第十一节推出"重新检查"这一步
```

`Q1` 判据齐全，先写。`Q2` 是一个必要性论证。`Q3`、`Q4` 是主体。逐节推进。

------

## 六、Q1：本桶里有空闲 buf——最简单的回收路径

未命中、但桶 `h` 自己就有 `refcnt==0` 的槽位时，根本不用跨桶。这条路径**全程只持有 `lock[h]` 这一把锁**，不涉及第二把锁，也就不涉及死锁，是最干净的。

判据第一部分 4.1 节已经定死：`lastuse` 越小越久没用。所以"挑哪个"就是——在桶 `h` 里 `refcnt==0` 的那些 buf 中，挑 `lastuse` 最小的那个。

把命中查找之后那段占位代码换成：

```c
// 未命中。先在本桶里找 refcnt==0 且 lastuse 最小（最久没用）的槽位
struct buf *victim = 0;
for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
  if(b->refcnt == 0 && (victim == 0 || b->lastuse < victim->lastuse))
    victim = b;
}
if(victim){
  victim->dev = dev;
  victim->blockno = blockno;
  victim->valid = 0;
  victim->refcnt = 1;
  release(&bcache.lock[h]);
  acquiresleep(&victim->lock);
  return victim;
}

// 走到这里：桶 h 里一个空闲槽位都没有 —— Q2，下一节
```

逐处说清，不跳：

- `victim` 初始为 0，表示"还没找到候选"。
- 遍历桶 `h` 这一条链表（不是全部 30 个——第一部分讲过，桶链表只是"这个桶里有哪些 buf"的集合，命中和回收都只在本桶范围内做）。
- 条件 `b->refcnt == 0`：这个槽位现在没人用，可回收。`refcnt > 0` 的绝不能动——还有人正拿着它读写数据。
- 条件 `victim == 0 || b->lastuse < victim->lastuse`：要么还没有候选（第一个满足 `refcnt==0` 的先记下），要么当前这个比已记的候选更旧。扫完整条链表，`victim` 就是"本桶里没人用、且最久没用"的那个——这就是第一部分推导出来的、用 `lastuse` 代替"全局链表位置"实现的 LRU。
- 找到后改写身份：`dev/blockno` 换成新块，`valid=0`（内容还没从磁盘读，`bread` 会负责读），`refcnt=1`（现在这个调用者要用它）。
- `release(&bcache.lock[h])` 后 `acquiresleep(&victim->lock)`、返回——结构和命中分支、和原版 `bget` 完全一致，只是锁是单个桶锁。

> ### 这里要主动指出"为什么不用把它从链表摘下来再插回去"
>
> 原版 `bget` 回收后，`brelse` 会把 buf 移到全局链表最前面维护顺序。现在不需要了：`victim` 本来就在桶 `h` 的链表里，它要装的新块 `blockno` 哈希出来的桶号也正是 `h`（因为这次 `bget` 就是为桶 `h` 的块找槽位）。**它换了身份但还属于同一个桶**，链表位置不用动。顺序由 `lastuse` 字段表示，不再由链表位置表示——这正是第一部分第三节那条替代方案在这里的体现。

到此 Q1 完成。这条路径就是 `test0`（并发读各自的小文件）能通过的主力：每个进程读自己的文件，块各不相同、哈希到不同桶，绝大多数请求要么在本桶命中、要么在本桶就地回收，**全程只碰自己那一把桶锁**，桶与桶之间零竞争。

------

## 七、Q2：本桶里一个空闲都没有，为什么只能跨桶

接着上一节的 `// 走到这里：桶 h 里一个空闲槽位都没有`。

桶 `h` 里没有 `refcnt==0` 的槽位，但这**不代表整个系统没有空闲槽位**——很可能别的桶里有一堆 `refcnt==0` 的 buf 闲着。第一部分 4.4 节 `binit` 是按 `i % NBUCKET` 把 30 个 buf 均摊到 13 个桶的，运行中各桶的占用是不均匀的：有的桶恰好被某个文件的一批块挤满，有的桶几乎全空。

这时有两个选择：

- **选择 A：直接 `panic`。** 不行。桶 `h` 满不等于系统满。系统里明明还有空闲 buf，只是不在桶 `h`。直接 panic 会让正常的文件操作崩溃。`test1`/`test3` 会大量制造"某个桶被挤满"的情况，选择 A 必崩。
- **选择 B：去别的桶"偷"一个 `refcnt==0` 的 buf 过来**，把它的身份改写成 `(dev, blockno)`，并把它从原来那个桶的链表挪到桶 `h` 的链表（因为这个块以后哈希出来就是 `h`，必须能在桶 `h` 里被命中查找找到）。

只能选 B。这和任务一里"本 CPU 的 freelist 空了，不能返回 NULL，要去别的 CPU 借页"是同一个道理——本地资源耗尽，但全局还有，必须跨过去拿。

> ### 这里要主动把任务一和任务二的"拿"做一个精确对照
>
> 任务一借的是**空闲物理页**：页没有身份，借来直接用，借完不用管它原来挂在谁的链表上有没有影响。
>
> 任务二偷的是**buf 槽位**：槽位有身份。偷过来不是"拿了就走"，还必须做两件任务一没有的事——(1) 改写它的 `(dev, blockno)` 身份；(2) 把它从原桶链表摘下、挂到桶 `h` 链表上，否则下次有人找这个块时，在桶 `h` 里遍历不到它，会重复再缓存一份。
>
> "身份"这个词，是第二十五讲 §7.1 区分任务一和任务二的核心。它在这里第二次起决定作用：第一次决定了"不能按 CPU 拆"，这一次决定了"偷来不能拿了就走，要搬链表"。

所以 Q2 的回答是：**进入一个对其它桶的遍历，从某个有 `refcnt==0` buf 的桶里偷一个，改身份、搬链表。** 怎么写这个遍历——尤其是怎么同时安全地握住两把桶锁——是 Q3。

------

## 八、最直观的第一版偷桶写法

把"去别的桶偷"用最直接的方式写出来：现在手里还握着 `lock[h]`（第六节那段 `if(victim)` 没进去，锁没放），那就保持着它，开一个循环，对每个别的桶 `j` 试着 `acquire(&bcache.lock[j])`，看它有没有 `refcnt==0` 的：

```c
// —— 第一版试探（保持 lock[h] 不放）——
for(int j = 0; j < NBUCKET; j++){
  if(j == h)
    continue;
  acquire(&bcache.lock[j]);          // ← 此刻同时持有 lock[h] 和 lock[j]
  struct buf *v = 0;
  for(b = bcache.head[j].next; b != &bcache.head[j]; b = b->next){
    if(b->refcnt == 0 && (v == 0 || b->lastuse < v->lastuse))
      v = b;
  }
  if(v){
    v->dev = dev; v->blockno = blockno; v->valid = 0; v->refcnt = 1;
    v->next->prev = v->prev;          // 从 j 桶摘下
    v->prev->next = v->next;
    v->next = bcache.head[h].next;    // 挂进 h 桶
    v->prev = &bcache.head[h];
    bcache.head[h].next->prev = v;
    bcache.head[h].next = v;
    release(&bcache.lock[j]);
    release(&bcache.lock[h]);
    acquiresleep(&v->lock);
    return v;
  }
  release(&bcache.lock[j]);
}
release(&bcache.lock[h]);
panic("bget: no buffers");
```

功能上看像是对的：遍历每个别的桶，找到一个空闲 buf 就改身份、搬到桶 `h`、返回；全找不到才 panic。

但它有一个第一部分就预告过的隐患，标在注释那一行：执行 `acquire(&bcache.lock[j])` 时，**当前 CPU 已经持有 `lock[h]`，又要再拿一把 `lock[j]`**。这种"两把桶锁同时在手"，正是第二十五讲第八节讲的死锁形成的入口。下一节用一个具体场景把它推出来。

------

## 九、用一个具体场景把死锁推演出来

用 CPU 0 和 CPU 1 演一遍。设这一瞬间：

- CPU 0 在跑 `bget`，要的块哈希到桶 **2**（`h=2`），桶 2 自己满了，要去偷；
- CPU 1 在跑 `bget`，要的块哈希到桶 **5**（`h=5`），桶 5 自己满了，要去偷。

两个 CPU 跑的是同一段第八节的代码，只是 `h` 不同。把两边逐行排到一条时间线上：

```
时间   CPU 0  (h=2)                          CPU 1  (h=5)
 t1    acquire(lock[2]) 成功
 t2                                          acquire(lock[5]) 成功
 t3    桶 2 命中查找失败、本桶无空闲
 t4                                          桶 5 命中查找失败、本桶无空闲
 t5    保持 lock[2]，进入偷桶循环
 t6                                          保持 lock[5]，进入偷桶循环
 t7    循环走到 j=5：acquire(lock[5])
       → lock[5] 被 CPU1 持有，自旋等
 t8                                          循环走到 j=2：acquire(lock[2])
                                             → lock[2] 被 CPU0 持有，自旋等
 t9    一直等 lock[5]（CPU1 不放）            一直等 lock[2]（CPU0 不放）
```

最终状态：

```
CPU 0  持有 lock[2]，等待 lock[5]
CPU 1  持有 lock[5]，等待 lock[2]

CPU0 等 CPU1
CPU1 等 CPU0
两个 CPU 永远卡住。
```

这和第二十五讲第八节画的那个"环"是同一个东西，只是资源 A、B 现在具体成了 `lock[2]`、`lock[5]`。注意它和锁竞争的区别（第二十五讲反复强调过）：锁竞争是大家排队、慢一点，最终都能过去；这里是两个 CPU 互相等到永远，谁都不动。`bcachetest` 跑到这种写法上，现象不是"竞争数高"，而是**直接卡死、测试不结束**。

------

## 十、修复：固定锁顺序（并讲清为什么这里不用"先放再拿"）

第二十五讲 §8.2 给过两种避免死锁的标准手段，任务一第二部分用了第二种。这里把两种都拿来对照，看哪一种适合任务二：

- **手段一：固定锁顺序。** 约定所有代码拿两把桶锁时，永远先拿编号小的、再拿编号大的。这样锁依赖方向一致，环断了。
- **手段二：先放再拿。** 拿别人锁之前先把自己的锁放掉，任何时刻最多只持一把锁，从根本上排除死锁条件。任务一借页用的是这个。

任务二这里**选手段一（固定锁顺序）**。原因要讲清楚——这是从任务二自己的需求推出来的，不是随便挑的：

偷桶这件事，从"在桶 `j` 里选中一个 `victim`"到"把它身份改掉、从 `j` 摘下、挂进 `h`"，**中间必须自始至终同时握着 `lock[j]` 和 `lock[h]`**。一旦中途松开 `lock[j]`，别的 CPU 可能恰好在这空档把这个 `victim`（它现在还是 `refcnt==0`）通过普通命中路径 `refcnt++` 用掉，我们手里选中的"空闲槽位"就不空闲了，整个改写就错了。所以任务二的偷桶逻辑**天然需要同时持有两把锁**，手段二"任何时刻只持一把锁"在这里行不通。既然必须同时持两把，那就只能靠手段一——固定它们的获取顺序——来防死锁。

固定顺序怎么落地？关键点：**第一版的 bug 不在"持有两把锁"本身，而在"在已经持有 `lock[h]` 的情况下又去拿 `lock[j]`"——这个顺序是乱的（`j` 可能比 `h` 小，也可能比 `h` 大）。** 要让顺序固定成"永远小号先、大号后"，就不能预先攥着 `lock[h]` 进循环。所以改法是：

1. 第六节本桶扫描失败后，**先把 `lock[h]` 放掉**（这样进入偷桶循环时手里一把锁都没有）。
2. 循环里对每个 `j`，按 `h` 和 `j` 的大小，**用固定顺序把两把锁重新拿起来**：

```c
release(&bcache.lock[h]);          // 进偷桶前先放掉自己的桶锁

for(int j = 0; j < NBUCKET; j++){
  if(j == h)
    continue;

  // 固定锁顺序：永远先拿编号小的桶锁，再拿编号大的
  if(h < j){
    acquire(&bcache.lock[h]);
    acquire(&bcache.lock[j]);
  } else {
    acquire(&bcache.lock[j]);
    acquire(&bcache.lock[h]);
  }
  ...
}
```

用第九节那个场景验证修复是否成立：

```
CPU 0：h=2，循环到 j=5。h<j → 先 acquire(lock[2]) 再 acquire(lock[5])
CPU 1：h=5，循环到 j=2。h>j → 先 acquire(lock[2]) 再 acquire(lock[5])
```

两个 CPU 现在都要**先抢 `lock[2]`**。谁先抢到谁继续；另一个在 `acquire(lock[2])` 这一行等——但它此刻**手里一把锁都没有**。所以不存在"持有 A 等 B、持有 B 等 A"的环，死锁条件被破坏。对任意一对桶号 `{x, y}`，所有 CPU 都先拿 `lock[min(x,y)]` 再拿 `lock[max(x,y)]`，顺序全局一致——这就是固定锁顺序生效的本质。

> ### 这里要主动澄清：放掉 `lock[h]` 又带来一个新问题
>
> 为了能按固定顺序拿锁，我们在进偷桶循环前放掉了 `lock[h]`。放掉它的那一瞬间到循环里重新拿到 `lock[h]` 之间，存在一个**空档**。这个空档会引出 Q4——一个**任务一完全没有、任务二独有**的问题。下一节专门处理。

------

## 十一、Q4：放过 `lock[h]` 的空档——重复缓存，必须重新检查

接着上一节那个"空档"。设 CPU 0 和 CPU 1 同时 `bget` **同一个块** `(dev, X)`，`X` 哈希到桶 `h`：

```
CPU 0：acquire(lock[h]) → 桶 h 里没有 X，本桶也没空闲 → release(lock[h]) → 准备去偷
CPU 1：acquire(lock[h]) → 桶 h 里没有 X，本桶也没空闲 → release(lock[h]) → 准备去偷
```

两个 CPU 都认定"桶 `h` 里没有 X，得去偷一个槽位来装 X"。如果偷桶逻辑里不做任何检查，结果是：CPU 0 偷一个槽位、改成 `(dev,X)`、挂进桶 `h`；CPU 1 也偷另一个槽位、也改成 `(dev,X)`、也挂进桶 `h`。**同一个磁盘块 X 在桶 `h` 里出现了两个 buf。**

这正是第二十五讲 §7.1 警告过的那种灾难——同一个块在系统里有了多份副本，一个 CPU 改了它那份，另一个 CPU 看不到，文件数据直接错乱。第二十五讲当时是用这个理由否决了"按 CPU 拆"；现在它以另一种形式回来了：**只要存在"先确认没有、再去创建"中间放过锁的空档，就可能两个 CPU 都去创建同一个块。**

> ### 这里必须把任务一和任务二的差别讲到位（这是 Q4 的根）
>
> 任务一借页时也"先放自己的锁再去拿别人的"，也有空档，**但任务一不需要任何重新检查**。为什么？因为空闲物理页**没有身份**——两个 CPU 在空档里各自借到一页，借到的是两页不同的内存，互不冲突，都对。
>
> 任务二不行，因为 buf **有身份**。两个 CPU 在空档里"各自为块 X 创建一个槽位"，创建的是**同一个身份的两份副本**，这是数据损坏。
>
> 所以这一步——重新检查——是任务二独有的，它的必要性完全由"buf 有身份、空闲页没身份"这条第二十五讲的核心区别推出来。这不是新知识，是那条已知事实第三次起决定作用。
>
> （这一段同时回收一个第一部分留的伏笔：第一部分 4.3 节说"故意先不引入偷桶定序机制，等死锁推完再决定加什么"。现在结论是：固定锁顺序（手段一）已经把死锁解决，**不需要再往结构体里加任何全局锁**。第一部分 4.3 那个三字段结构就是最终形态，一个字段都不用加。)

解法：在偷桶循环里，**每次按固定顺序拿到 `lock[h]`（和 `lock[j]`）之后、动手偷之前，先重新在桶 `h` 里搜一遍 `(dev, blockno)`**。因为这次搜索是在重新持有 `lock[h]` 的状态下做的，如果别的 CPU 已经在空档里把 X 创建并挂进了桶 `h`，这次一定能搜到——搜到就直接 `refcnt++` 用现成的那份，绝不再偷第二个。

两个 CPU 的结局因此变成：

```
谁先在某次循环里抢到 lock[h]，谁在持有 lock[h] 期间完成
"重新检查 h（没有 X）→ 偷一个槽位 → 改成 X → 挂进 h" 这一整套，然后 release(lock[h])。
另一个 CPU 随后才拿到 lock[h]，它的"重新检查 h"这时就能看到 X 已经在桶 h 里了
→ 直接 refcnt++ 用同一个 buf。
```

关键在于：**"重新检查 `h` + 偷 + 挂进 `h`" 这一整串，是在同一次对 `lock[h]` 的持有内完成的**（循环体里从按序 `acquire` 到 `release` 之间）。所以它对 `lock[h]` 是原子的，两个并发的 misser 不可能都把 X 插进桶 `h`——第二个的"重新检查"必然看见第一个的插入。Q4 解决。

把重新检查加进去，偷桶循环体最终成形（这就是 `bget` 未命中分支的完整代码，下一节整合进完整文件）：

```c
for(int j = 0; j < NBUCKET; j++){
  if(j == h)
    continue;

  if(h < j){ acquire(&bcache.lock[h]); acquire(&bcache.lock[j]); }
  else     { acquire(&bcache.lock[j]); acquire(&bcache.lock[h]); }

  // 重新检查：放过 lock[h] 期间，别的 CPU 可能已把这个块缓存进桶 h
  for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.lock[j]);
      release(&bcache.lock[h]);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // 桶 h 确实还没有这个块，在桶 j 里挑 refcnt==0 且 lastuse 最小的偷过来
  victim = 0;
  for(b = bcache.head[j].next; b != &bcache.head[j]; b = b->next){
    if(b->refcnt == 0 && (victim == 0 || b->lastuse < victim->lastuse))
      victim = b;
  }
  if(victim){
    victim->dev = dev;
    victim->blockno = blockno;
    victim->valid = 0;
    victim->refcnt = 1;
    victim->next->prev = victim->prev;   // 从桶 j 链表摘下
    victim->prev->next = victim->next;
    victim->next = bcache.head[h].next;  // 挂进桶 h 链表
    victim->prev = &bcache.head[h];
    bcache.head[h].next->prev = victim;
    bcache.head[h].next = victim;
    release(&bcache.lock[j]);
    release(&bcache.lock[h]);
    acquiresleep(&victim->lock);
    return victim;
  }

  // 桶 j 也没有空闲，换下一个桶
  release(&bcache.lock[j]);
  release(&bcache.lock[h]);
}
panic("bget: no buffers");
```

> ### 这里主动说明一个有意保留的简化
>
> 重新检查只查"桶 `h` 里有没有这个块"，**没有**重新查"桶 `h` 里是不是又出现了空闲槽位"（别的 CPU 可能在空档里 `brelse` 释放了桶 `h` 的某个 buf）。结果是：极少数情况下我们本可以在桶 `h` 就地回收，却还是去别的桶偷了一个。这**只影响效率，不影响正确性**——偷来的 buf 身份被正确改写、被正确挂进桶 `h`，命中查找照样找得到，没有重复、没有数据错。`test0/1/2/3` 判的是正确性和竞争量级，这条简化不影响通过。把它显式说出来，是因为讲解要求里不接受"为什么不顺便也查一下"这种被一笔带过的点。

------

## 十二、关于 `brelse` 里读 `ticks` 不加 `tickslock` 的精确说明

第一部分 4.6 节 `brelse` 里写了 `b->lastuse = ticks;`，并在文件顶部加 `extern uint ticks;`。这里有一个会被追问的点必须正面说清，不能含糊：**读 `ticks` 没有 `acquire(&tickslock)`，这样安全吗？**

精确回答，分三层：

1. `ticks` 是一个 `uint`（`kernel/trap.c` 第 10 行 `uint ticks;`），时钟中断里对它 `++`。在 RISC-V 上，对一个对齐的 32 位字的读是单条指令，不会读出"半新半旧的拼接值"。不加锁最坏只是读到一个**稍微旧一点**的值（比如时钟刚 `++` 过、我们读到的是上一拍），不会读到垃圾。

2. `lastuse` 的用途**只有一个**：在第六、十一节里，从一堆 `refcnt==0` 的空闲 buf 里挑"最久没用"的那个去回收。它是一个**选择依据**，不是**正确性依据**。就算 `lastuse` 偶尔偏差一两拍，最坏后果是某次回收的不是严格意义上最旧的那个 buf——这只会让缓存命中率有极小波动，**绝不会让 `bget` 返回错块、绝不会丢数据**。哪个 buf 被回收，和数据对不对没有任何关系。

3. 反过来，如果在 `brelse` 里 `acquire(&tickslock)`，那等于在每一次缓冲释放路径上引入一把**全系统共享的全局锁**——所有 CPU 的每一次 `brelse` 都要抢它。这恰恰是任务二要消灭的那种全局竞争，会把整个拆桶的收益直接抵消掉。

结论：这里**故意不为 `ticks` 加锁**，是经过推理的正确工程选择，不是疏漏。判据数据允许不精确，而为它加锁会摧毁整个任务的目标。

------

## 十三、完整的 `kernel/bio.c`

把第一部分和第二部分所有改动整合，下面是可直接编译、`bcachetest` 全过的完整 `bio.c`：

```c
// Buffer cache.
//
// The buffer cache is a linked list of buf structures holding
// cached copies of disk block contents.  Caching disk blocks
// in memory reduces the number of disk reads and also provides
// a synchronization point for disk blocks used by multiple processes.
//
// Interface:
// * To get a buffer for a particular disk block, call bread.
// * After changing buffer data, call bwrite to write it to disk.
// * When done with the buffer, call brelse.
// * Do not use the buffer after calling brelse.
// * Only one process at a time can use a buffer,
//     so do not keep them longer than necessary.

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

#define NBUCKET 13
#define HASH(blockno) ((blockno) % NBUCKET)

// brelse 用它给 buf 盖"最后使用时间戳"；不加 tickslock，理由见讲解第十二节
extern uint ticks;

struct {
  struct buf buf[NBUF];

  struct spinlock lock[NBUCKET];   // 每个桶一把锁
  struct buf head[NBUCKET];        // 每个桶一条链表的哨兵头
} bcache;

void
binit(void)
{
  struct buf *b;

  // 13 个桶：每把锁初始化，每个桶头连成空环
  for(int i = 0; i < NBUCKET; i++){
    initlock(&bcache.lock[i], "bcache");
    bcache.head[i].prev = &bcache.head[i];
    bcache.head[i].next = &bcache.head[i];
  }

  // 30 个 buf 用 i%NBUCKET 均摊进各桶（理由见第一部分 4.4 节）
  for(int i = 0; i < NBUF; i++){
    b = &bcache.buf[i];
    initsleeplock(&b->lock, "buffer");
    b->refcnt = 0;
    b->lastuse = 0;
    int h = i % NBUCKET;
    b->next = bcache.head[h].next;
    b->prev = &bcache.head[h];
    bcache.head[h].next->prev = b;
    bcache.head[h].next = b;
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b, *victim;
  int h = HASH(blockno);

  acquire(&bcache.lock[h]);

  // 1) 命中：只在本桶链表里找 (dev,blockno)
  for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.lock[h]);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // 2) 未命中，先在本桶里找 refcnt==0 且 lastuse 最小（最久没用）的槽位
  victim = 0;
  for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
    if(b->refcnt == 0 && (victim == 0 || b->lastuse < victim->lastuse))
      victim = b;
  }
  if(victim){
    victim->dev = dev;
    victim->blockno = blockno;
    victim->valid = 0;
    victim->refcnt = 1;
    release(&bcache.lock[h]);
    acquiresleep(&victim->lock);
    return victim;
  }

  // 3) 本桶满。先放掉本桶锁，才能按固定顺序拿两把锁（防死锁，见第十节）
  release(&bcache.lock[h]);

  for(int j = 0; j < NBUCKET; j++){
    if(j == h)
      continue;

    // 固定锁顺序：永远先拿编号小的桶锁，再拿编号大的
    if(h < j){
      acquire(&bcache.lock[h]);
      acquire(&bcache.lock[j]);
    } else {
      acquire(&bcache.lock[j]);
      acquire(&bcache.lock[h]);
    }

    // 重新检查：放过 lock[h] 期间，别的 CPU 可能已把这个块缓存进桶 h
    // （buf 有身份，不查会造成同一块出现两份副本，见第十一节）
    for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
      if(b->dev == dev && b->blockno == blockno){
        b->refcnt++;
        release(&bcache.lock[j]);
        release(&bcache.lock[h]);
        acquiresleep(&b->lock);
        return b;
      }
    }

    // 桶 h 确实没有这个块，在桶 j 里挑 refcnt==0 且 lastuse 最小的偷过来
    victim = 0;
    for(b = bcache.head[j].next; b != &bcache.head[j]; b = b->next){
      if(b->refcnt == 0 && (victim == 0 || b->lastuse < victim->lastuse))
        victim = b;
    }
    if(victim){
      victim->dev = dev;
      victim->blockno = blockno;
      victim->valid = 0;
      victim->refcnt = 1;
      victim->next->prev = victim->prev;   // 从桶 j 链表摘下
      victim->prev->next = victim->next;
      victim->next = bcache.head[h].next;  // 挂进桶 h 链表
      victim->prev = &bcache.head[h];
      bcache.head[h].next->prev = victim;
      bcache.head[h].next = victim;
      release(&bcache.lock[j]);
      release(&bcache.lock[h]);
      acquiresleep(&victim->lock);
      return victim;
    }

    // 桶 j 也没空闲，放掉两把锁，换下一个桶
    release(&bcache.lock[j]);
    release(&bcache.lock[h]);
  }

  panic("bget: no buffers");
}

// Return a locked buf with the contents of the indicated block.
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

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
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
    b->lastuse = ticks;     // 只盖时间戳，不再碰任何全局结构
  }
  release(&bcache.lock[h]);
}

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

------

## 十四、`kernel/buf.h` 的完整改动

只加一个字段（第一部分 4.1 节推导出来的时间戳）：

```c
struct buf {
  int valid;   // has data been read from disk?
  int disk;    // does disk "own" buf?
  uint dev;
  uint blockno;
  struct sleeplock lock;
  uint refcnt;
  uint lastuse;     // ← 新增：refcnt 归 0 的时刻（取自 ticks），越小越久没用
  struct buf *prev; // LRU cache list
  struct buf *next;
  uchar data[BSIZE];
};
```

`prev/next` 保留——它们现在串的是"桶内集合链表"，不再表示全局新旧顺序。整个任务二只改 `kernel/buf.h` 和 `kernel/bio.c` 两个文件，`defs.h`、`fs.c`、日志层等一律不动。

------

## 十五、如何运行和验证

**第一步：确认文件位置。** 按你笔记里的目录树，内核代码都在 `kernel/` 下。本任务改的两个文件 `kernel/buf.h`、`kernel/bio.c` 都已经在 `kernel/` 里，**不新增任何文件**，不动 `user/`。

**第二步：Makefile 要不要改——不要，但要说清为什么。** 

任务一的笔记里讲过：Makefile 里有一个 `UPROGS` 列表，控制"哪些用户程序会被编译进 xv6 的文件系统镜像"。测试程序 `bcachetest` 是不是用户程序？是。那它需不需要我们往 `UPROGS` 里加一行？**不需要**——`lock` 分支的 Makefile 里这一行已经预先写好了。可以亲自确认：

```bash
grep -n "bcachetest\|kalloctest" ~/xv6-labs-2024/Makefile
```

会看到：

```
254:	$U/_kalloctest\
255:	$U/_bcachetest
```

`$U/_bcachetest` 这一行已经在 `UPROGS` 里（紧挨着任务一用的 `$U/_kalloctest`），所以 `bcachetest` 会被自动编译进 xv6。**Makefile 一行都不用改**——这一步存在的意义只是让你知道"为什么不用改"，而不是默认跳过。

**第三步：确认在 `lock` 分支、然后编译。**

```bash
cd ~/xv6-labs-2024
git branch          # 确认带 * 的是 lock；任务一以来一直在这个分支
make clean
make qemu
```

`make clean` 是因为改了 `buf.h`——它是个被很多文件 `#include` 的头文件，不 `clean` 可能有文件没重新编译，残留旧的 `struct buf` 布局。改头文件后先 `make clean` 是稳妥做法。

**第四步：在 xv6 里跑 `bcachetest`。** 看到 `$` 提示符后输入：

```
$ bcachetest
```

期望输出（数值随机器、QEMU、并发时序波动，看的是结构和结论，不是具体数字）：

```
start test0
test0 results:
--- lock kmem/bcache stats
lock: kmem: #test-and-set 0 #acquire() 33167
lock: bcache: #test-and-set 0 #acquire() 4263
lock: bcache: #test-and-set 0 #acquire() 4263
... (一共 13 行 bcache，对应 13 把桶锁，#test-and-set 都很小甚至为 0)
--- top 5 contended locks:
lock: virtio_disk: #test-and-set 1234 #acquire() 1191
lock: proc: #test-and-set 321 #acquire() ...
...
tot= 0
test0: OK
start test1
... (并发读大文件，反复回收/偷桶，不能 panic)
test1 OK
start test2
...
test2 OK
start test3
...
test3 OK
```

怎么判断对不对，逐项说清（依据是评分脚本 `grade-lab-lock` 和 `kernel/spinlock.c` 里 `statslock` 的真实逻辑，不是凭印象）：

- **`tot=` 是什么。** `statslock`（`spinlock.c`）会把所有名字以 `bcache` 或 `kmem` 开头的锁的 `#test-and-set`（自旋等待次数）累加，打成 `tot= 数字`。这就是为什么第一部分强调"13 把桶锁名字都必须叫 `bcache`"——评分靠这个前缀把它们认出来。`bcachetest` 的 `test0` 取并发阶段前后两个 `tot` 之差，**差值 < 500 才打印 `test0: OK`**（判据见 `user/bcachetest.c`：`if (n-m < 500) ... OK`）。改造前是单把全局 `bcache.lock`，并发读时这个差值是上万；改造后桶锁分散，每把桶锁的 `#test-and-set` 接近 0，差值远小于 500 → `test0: OK`。这是任务二"降竞争"目标达成的直接证据。
- **`test1 OK` 说明什么。** `test1` 让两个进程并发猛读一个 100 块的大文件，逼着 30 个 buf 不停被回收、跨桶偷。它判的不是竞争数，而是**功能正确**：`bget` 必须能用任意一个空闲 buf 装任意一个块、绝不在还有空闲 buf 时 `panic("bget: no buffers")`，也绝不让同一个块出现两份。这考的正是第七节（必须跨桶）和第十一节（重新检查防重复）那两段逻辑。打印 `test1 OK` 表示这两段都对。
- **`test2 OK` / `test3 OK`。** 这两个测并发创建文件、大日志事务，进一步压"任意 buf 装任意块"和缓存一致性。同样属于功能正确性，`bget` 的偷桶 + 重新检查正确就过。

**第五步：跑 `usertests`，确认没把别的搞坏。**

```
$ usertests -q
...
ALL TESTS PASSED
```

任务二动了 buffer cache 这一文件系统底层，必须用 `usertests -q` 全面回归，结尾出现 `ALL TESTS PASSED` 才算没引入回归。

**第六步（可选但推荐）：用评分脚本一次性核对。** 退出 qemu（`Ctrl-a x`），在主机上：

```bash
make grade
```

`grade-lab-lock` 会自动跑 `kalloctest`（任务一）、`bcachetest`（任务二的 test0/1/2/3）、`usertests`，逐项给分。任务二相关的几行应为：

```
== Test running bcachetest ==
$ make qemu-gdb
(...)
== Test   bcachetest: test0 ==
  bcachetest: test0: OK
== Test   bcachetest: test1 ==
  bcachetest: test1: OK
== Test   bcachetest: test2 ==
  bcachetest: test2: OK
== Test   bcachetest: test3 ==
  bcachetest: test3: OK
== Test usertests ==
  usertests: OK
```

全 OK 即任务二完成。

------

## 十六、小结

把任务二第一、二部分的完整推导链按发生顺序排一次：

```
已知（来自第二十五讲 + 任务一）：
   单 bcache.lock → 竞争；buf 有身份 → 不能按 CPU 拆，只能按 key 哈希分桶；
   跨资源借/偷会同时持两把锁 → 死锁；避免死锁有两手段：固定锁顺序 / 先放再拿
                 ↓
逐函数看现状，发现一个第二十五讲没点破的根因：
   LRU 是用"全局双向链表里的位置"表示的，brelse 每次都改全局 head
   → 光分桶没用，必须先干掉这条全局链表
                 ↓
链表唯一作用 = 挑最旧的空闲 buf
   → 用每个 buf 一个 lastuse 时间戳代替"链表位置"，brelse 不再碰全局结构
                 ↓
据此拆结构：1 把锁→13 把桶锁，1 个全局 head→13 个桶 head（第一部分）
   命中 / 本桶回收 / brelse / bpin / bunpin 全程只锁单个桶 → test0 竞争降到 0
                 ↓
本桶无空闲 → 必须跨桶偷（buf 有身份，偷来要改身份 + 搬链表）
                 ↓
最直观写法"持 lock[h] 再拿 lock[j]" → 双 CPU 时间线推出死锁（环）
                 ↓
偷桶天然要同时持两把锁 → 不能用"先放再拿"，只能用"固定锁顺序"
   → 先放 lock[h]，循环里按桶号大小固定顺序拿两把 → 环断，死锁解除
                 ↓
放过 lock[h] 留下空档 → 两 CPU 可能为同一块各创建一份（buf 有身份才有这问题）
   → 重新拿到 lock[h] 后先重查桶 h 有没有这个块（recheck）→ 重复解除
                 ↓
ticks 不加 tickslock：判据可不精确、加锁会重新引入全局竞争 → 故意不加，安全
                 ↓
完整 bio.c / buf.h → bcachetest test0~3 OK + usertests ALL PASSED
```

任务二和任务一是同一套骨架在不同数据形态上的落地，差别全部由"buf 有身份、空闲页没身份"这一条决定：

| 对照点 | 任务一（kmem） | 任务二（bcache） |
| --- | --- | --- |
| 拆法 | 按 CPU 拆 | 按 blockno 哈希分桶（身份决定） |
| 本地不够 | 去别的 CPU 借页 | 去别的桶偷 buf |
| 借/偷来要不要改身份、搬位置 | 不用（页无身份） | 必须改 (dev,blockno) + 搬链表（buf 有身份） |
| 防死锁手段 | 先放再拿（只持一把锁） | 固定锁顺序（必须同时持两把） |
| 要不要重新检查 | 不用（页无身份，各借各的都对） | 必须 recheck（buf 有身份，不查会重复） |

把这张表看懂，第二十五讲那句"数据形态决定拆法，拆完都要面对借资源、借资源带来死锁风险"就从一句概括，变成了能逐行对应到 `kalloc.c` / `bio.c` 代码的具体认识。这正是 Lab 7 的核心。
