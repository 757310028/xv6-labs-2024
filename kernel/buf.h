struct buf {
  int valid;
  int disk;
  uint dev;
  uint blockno;
  struct sleeplock lock;
  uint refcnt;
  uint lastuse;          // ← 新增
  struct buf *prev;
  struct buf *next;
  uchar data[BSIZE];
};