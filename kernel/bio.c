// Buffer cache.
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

extern uint ticks;

struct {
  struct buf buf[NBUF];
  struct spinlock lock[NBUCKET];
  struct buf head[NBUCKET];
} bcache;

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

static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;
  int h = HASH(blockno);

  acquire(&bcache.lock[h]);

  for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.lock[h]);
      acquiresleep(&b->lock);
      return b;
    }
  }

  struct buf *victim = 0;
  for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
    if(b->refcnt == 0 && (victim == 0 || b->lastuse < victim->lastuse))
      victim = b;
  }
  if(victim){
    victim->dev = dev;  victim->blockno = blockno;
    victim->valid = 0;  victim->refcnt = 1;
    release(&bcache.lock[h]);
    acquiresleep(&victim->lock);
    return victim;
  }

  release(&bcache.lock[h]);

  for(int j = 0; j < NBUCKET; j++){
    if(j == h) continue;

    if(h < j){ acquire(&bcache.lock[h]); acquire(&bcache.lock[j]); }
    else      { acquire(&bcache.lock[j]); acquire(&bcache.lock[h]); }

    for(b = bcache.head[h].next; b != &bcache.head[h]; b = b->next){
      if(b->dev == dev && b->blockno == blockno){
        b->refcnt++;
        release(&bcache.lock[j]);
        release(&bcache.lock[h]);
        acquiresleep(&b->lock);
        return b;
      }
    }

    victim = 0;
    for(b = bcache.head[j].next; b != &bcache.head[j]; b = b->next){
      if(b->refcnt == 0 && (victim == 0 || b->lastuse < victim->lastuse))
        victim = b;
    }
    if(victim){
      victim->dev = dev;  victim->blockno = blockno;
      victim->valid = 0;  victim->refcnt = 1;
      victim->next->prev = victim->prev;
      victim->prev->next = victim->next;
      victim->next = bcache.head[h].next;
      victim->prev = &bcache.head[h];
      bcache.head[h].next->prev = victim;
      bcache.head[h].next = victim;
      release(&bcache.lock[j]);
      release(&bcache.lock[h]);
      acquiresleep(&victim->lock);
      return victim;
    }

    release(&bcache.lock[j]);
    release(&bcache.lock[h]);
  }
  panic("bget: no buffers");
}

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

void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  int h = HASH(b->blockno);
  acquire(&bcache.lock[h]);
  b->refcnt--;
  if(b->refcnt == 0)
    b->lastuse = ticks;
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