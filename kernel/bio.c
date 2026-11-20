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

extern uint ticks;

#define NBUCKET 13

struct bucket {
  struct spinlock lock;
  struct buf head;
};

struct {
  struct spinlock lock;
  struct buf buf[NBUF];

  struct bucket bucket[NBUCKET];
} bcache;

int hash(uint blockno) {
  return blockno % NBUCKET;
}

void
binit(void)
{
  struct buf *b;

  initlock(&bcache.lock, "bcache");

  for (int i = 0; i < NBUCKET; ++i) {
    initlock(&bcache.bucket[i].lock, "bcache");
    bcache.bucket[i].head.prev = &bcache.bucket[i].head;
    bcache.bucket[i].head.next = &bcache.bucket[i].head;
  }

  for (b = bcache.buf; b < bcache.buf+NBUF; b++) {
    initsleeplock(&b->lock, "buffer");
    b->next = bcache.bucket[0].head.next;
    b->prev = &bcache.bucket[0].head;
    bcache.bucket[0].head.next->prev = b;
    bcache.bucket[0].head.next = b;
  }
  
  // Create linked list of buffers
  // bcache.head.prev = &bcache.head;
  // bcache.head.next = &bcache.head;
  // for(b = bcache.buf; b < bcache.buf+NBUF; b++){
  //   b->next = bcache.head.next;
  //   b->prev = &bcache.head;
  //   initsleeplock(&b->lock, "buffer");
  //   bcache.head.next->prev = b;
  //   bcache.head.next = b;
  // }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;

  uint idx = hash(blockno);
  acquire(&bcache.bucket[idx].lock);

  for (b = bcache.bucket[idx].head.next; b != &bcache.bucket[idx].head; b = b->next) {
    if (b->dev == dev && b->blockno == blockno) {
      b->refcnt++;
      release(&bcache.bucket[idx].lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // Not cached
  release(&bcache.bucket[idx].lock);
  acquire(&bcache.lock);
  acquire(&bcache.bucket[idx].lock);
  for (b = bcache.bucket[idx].head.next; b != &bcache.bucket[idx].head; b = b->next) {
    if (b->dev == dev && b->blockno == blockno) {
      b->refcnt++;
      release(&bcache.bucket[idx].lock);
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  struct buf *victim = &bcache.buf[0];
  for (int i = 1; i < NBUF; ++i) {
    acquiresleep(&bcache.buf[i].lock);
    if (bcache.buf[i].refcnt == 0) {
      if (victim->refcnt != 0 || bcache.buf[i].timestamp < victim->timestamp) {
        victim = &bcache.buf[i];
      }
    }
    releasesleep(&bcache.buf[i].lock);
  }
  if (victim == &bcache.buf[0] && victim->refcnt != 0) {
    panic("bget: no buffers");
  }

  uint old_idx = hash(victim->blockno);
  if (old_idx != idx) {
    acquire(&bcache.bucket[old_idx].lock);
  }

  victim->next->prev = victim->prev;
  victim->prev->next = victim->next;

  if (old_idx != idx) {
    release(&bcache.bucket[old_idx].lock);
  }

  victim->dev = dev; victim->blockno = blockno; victim->valid = 0; victim->refcnt = 1; victim->timestamp = ticks;

  victim->next = bcache.bucket[idx].head.next;
  victim->prev = &bcache.bucket[idx].head;
  bcache.bucket[idx].head.next->prev = victim;
  bcache.bucket[idx].head.next = victim;

  release(&bcache.bucket[idx].lock);
  release(&bcache.lock);

  acquiresleep(&victim->lock);

  return victim;

  // acquire(&bcache.lock);

  // // Is the block already cached?
  // for(b = bcache.head.next; b != &bcache.head; b = b->next){
  //   if(b->dev == dev && b->blockno == blockno){
  //     b->refcnt++;
  //     release(&bcache.lock);
  //     acquiresleep(&b->lock);
  //     return b;
  //   }
  // }

  // // Not cached.
  // // Recycle the least recently used (LRU) unused buffer.
  // for(b = bcache.head.prev; b != &bcache.head; b = b->prev){
  //   if(b->refcnt == 0) {
  //     b->dev = dev;
  //     b->blockno = blockno;
  //     b->valid = 0;
  //     b->refcnt = 1;
  //     release(&bcache.lock);
  //     acquiresleep(&b->lock);
  //     return b;
  //   }
  // }
  // panic("bget: no buffers");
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
// Move to the head of the most-recently-used list.
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  uint idx = hash(b->blockno);
  acquire(&bcache.bucket[idx].lock);
  b->refcnt--;

  if (b->refcnt == 0) {
    b->timestamp = ticks;
  }
  release(&bcache.bucket[idx].lock);

  //acquire(&bcache.lock);
  //b->refcnt--;
  //if (b->refcnt == 0) {
  //  // no one is waiting for it.
  //  b->next->prev = b->prev;
  //  b->prev->next = b->next;
  //  b->next = bcache.head.next;
  //  b->prev = &bcache.head;
  //  bcache.head.next->prev = b;
  //  bcache.head.next = b;
  //}
  //
  //release(&bcache.lock);
}

void
bpin(struct buf *b) {
  uint idx = hash(b->blockno);

  acquire(&bcache.bucket[idx].lock);
  b->refcnt++;
  release(&bcache.bucket[idx].lock);
}

void
bunpin(struct buf *b) {
  uint idx = hash(b->blockno);

  acquire(&bcache.bucket[idx].lock);
  b->refcnt--;
  release(&bcache.bucket[idx].lock);
}


