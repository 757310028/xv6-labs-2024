#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "e1000_dev.h"

#define TX_RING_SIZE 16
static struct tx_desc tx_ring[TX_RING_SIZE] __attribute__((aligned(16)));
static char *tx_bufs[TX_RING_SIZE];

#define RX_RING_SIZE 16
static struct rx_desc rx_ring[RX_RING_SIZE] __attribute__((aligned(16)));
static char *rx_bufs[RX_RING_SIZE];

// remember where the e1000's registers live.
static volatile uint32 *regs;

struct spinlock e1000_lock;

// called by pci_init().
// xregs is the memory address at which the
// e1000's registers are mapped.
void
e1000_init(uint32 *xregs)
{
  int i;

  initlock(&e1000_lock, "e1000");

  regs = xregs;

  // Reset the device
  regs[E1000_IMS] = 0; // disable interrupts
  regs[E1000_CTL] |= E1000_CTL_RST;
  regs[E1000_IMS] = 0; // redisable interrupts
  __sync_synchronize();

  // [E1000 14.5] Transmit initialization
  memset(tx_ring, 0, sizeof(tx_ring));
  for (i = 0; i < TX_RING_SIZE; i++) {
    tx_ring[i].status = E1000_TXD_STAT_DD;
    tx_bufs[i] = 0;
  }
  regs[E1000_TDBAL] = (uint64) tx_ring;
  if(sizeof(tx_ring) % 128 != 0)
    panic("e1000");
  regs[E1000_TDLEN] = sizeof(tx_ring);
  regs[E1000_TDH] = regs[E1000_TDT] = 0;
  
  // [E1000 14.4] Receive initialization
  memset(rx_ring, 0, sizeof(rx_ring));
  for (i = 0; i < RX_RING_SIZE; i++) {
    rx_bufs[i] = kalloc();
    if (!rx_bufs[i])
      panic("e1000");
    rx_ring[i].addr = (uint64) rx_bufs[i];
  }
  regs[E1000_RDBAL] = (uint64) rx_ring;
  if(sizeof(rx_ring) % 128 != 0)
    panic("e1000");
  regs[E1000_RDH] = 0;
  regs[E1000_RDT] = RX_RING_SIZE - 1;
  regs[E1000_RDLEN] = sizeof(rx_ring);

  // filter by qemu's MAC address, 52:54:00:12:34:56
  regs[E1000_RA] = 0x12005452;
  regs[E1000_RA+1] = 0x5634 | (1<<31);
  // multicast table
  for (int i = 0; i < 4096/32; i++)
    regs[E1000_MTA + i] = 0;

  // transmitter control bits.
  regs[E1000_TCTL] = E1000_TCTL_EN |  // enable
    E1000_TCTL_PSP |                  // pad short packets
    (0x10 << E1000_TCTL_CT_SHIFT) |   // collision stuff
    (0x40 << E1000_TCTL_COLD_SHIFT);
  regs[E1000_TIPG] = 10 | (8<<10) | (6<<20); // inter-pkt gap

  // receiver control bits.
  regs[E1000_RCTL] = E1000_RCTL_EN | // enable receiver
    E1000_RCTL_BAM |                 // enable broadcast
    E1000_RCTL_SZ_2048 |             // 2048-byte rx buffers
    E1000_RCTL_SECRC;                // strip CRC
  
  // ask e1000 for receive interrupts.
  regs[E1000_RDTR] = 0; // interrupt after every received packet (no timer)
  regs[E1000_RADV] = 0; // interrupt after every packet (no timer)
  regs[E1000_IMS] = (1 << 7); // RXDW -- Receiver Descriptor Write Back
}

int
e1000_transmit(char *buf, int len)
{
  // 获取自旋锁，保护共享描述符环和指针，防止多核并发踩踏
  acquire(&e1000_lock);

  // 1. 读取当前的发送尾指针 TDT，它指示软件“下一个应该填写的描述符槽”
  uint32 i = regs[E1000_TDT];

  // 2. 检查该槽的 DD（Descriptor Done）位
  //    DD=0 表示网卡还在处理该槽的上一次发送，硬件尚未归还，发送环已满
  if ((tx_ring[i].status & E1000_TXD_STAT_DD) == 0) {
    release(&e1000_lock);
    return -1;  // 队列满，通知上层稍后重试
  }

  // 3. 该槽可用，且 DD=1 说明硬件已完成上次发送，可以安全释放旧缓冲区
  //    tx_bufs[i] 记录的是虚拟地址，软件用它对旧内存做 kfree
  if (tx_bufs[i]) {
    kfree(tx_bufs[i]);
    tx_bufs[i] = 0;   // 清空避免野指针
  }

  // 4. 填充当前描述符，把新帧的信息告诉网卡
  tx_ring[i].addr   = (uint64) buf;    // 数据缓冲区物理地址（1:1 直接映射）
  tx_ring[i].length = (uint16) len;    // 帧的实际长度（不是整页大小）
  tx_ring[i].status = 0;              // 清零状态，使 DD 复位，硬件发完后会写回 DD=1
  tx_ring[i].cmd    = E1000_TXD_CMD_RS   // RS: 要求发送完毕报告状态（写 DD）
                    | E1000_TXD_CMD_EOP; // EOP: 本描述符就是完整一帧的结尾

  // 5. 同步软件“私账”，记录本次 buf 的虚拟地址，供下次覆盖时释放
  tx_bufs[i] = buf;

  // 6. 推动尾指针 TDT，告诉网卡已经有新任务挂入环中
  regs[E1000_TDT] = (i + 1) % TX_RING_SIZE;

  // 释放锁
  release(&e1000_lock);
  return 0;
}

static void
e1000_recv(void)
{
  // 外层循环：只要环里还有新帧，就继续处理
  while (1) {
    // 获取自旋锁，保护接收描述符环、rx_bufs、RDT 寄存器
    acquire(&e1000_lock);

    // 1. 计算软件下一个应该检查的描述符槽
    //    RDT 是软件最后处理完并交还给硬件的槽位，因此下一个需要检查的是 RDT+1
    uint32 i = (regs[E1000_RDT] + 1) % RX_RING_SIZE;

    // 2. 检查该槽的 DD（Descriptor Done）位
    //    DD=0 表示网卡还没有写完任何新数据，没有更多待处理的帧
    if ((rx_ring[i].status & E1000_RXD_STAT_DD) == 0) {
      release(&e1000_lock);   // 释放锁
      break;                  // 退出循环，本次中断处理结束
    }

    // 3. DD=1，说明网卡已经将一个完整的帧 DMA 到了这个槽的缓冲区
    //    取出软件记账的虚拟地址和硬件回填的实际帧长度
    char *cur_buf = rx_bufs[i];
    int   cur_len = rx_ring[i].length;

    // 4. 在这个槽归还给网卡之前，必须立即分配一块新缓冲区来取代它
    //    因为 cur_buf 的使用权马上就要移交给协议栈，网卡不能再向它写入
    char *new_buf = kalloc();
    if (!new_buf) {
      release(&e1000_lock);   // panic 前释放锁，避免带着锁死机
      panic("e1000_recv: kalloc");
    }

    // 5. 更新软件记账和硬件描述符
    rx_bufs[i]      = new_buf;             // 软件记账：第 i 槽换成新缓冲区
    rx_ring[i].addr = (uint64) new_buf;    // 硬件描述符：指向新缓冲区的物理地址
    rx_ring[i].status = 0;                 // 清零状态（主要清零 DD），让网卡知道该槽可用

    // 6. 推进接收尾指针 RDT，将第 i 个槽正式交还给网卡硬件
    regs[E1000_RDT] = i;

    // 7. 所有共享数据修改完毕，立即释放锁
    release(&e1000_lock);

    // 8. 在锁外将收到的帧上交给协议栈
    //    这行必须放在锁外，因为 net_rx 内部可能会立即回复 ARP，
    //    从而回调 e1000_transmit，如果此时仍持有锁就会死锁
    net_rx(cur_buf, cur_len);

    // 下一轮循环会重新获取锁，并从新的 (RDT+1) 开始检查下一个槽
  }
}

void
e1000_intr(void)
{
  // tell the e1000 we've seen this interrupt;
  // without this the e1000 won't raise any
  // further interrupts.
  regs[E1000_ICR] = 0xffffffff;

  e1000_recv();
}
