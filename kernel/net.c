#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "net.h"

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

// xv6's ethernet and IP addresses
static uint8 local_mac[ETHADDR_LEN] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint32 local_ip = MAKE_IP_ADDR(10, 0, 2, 15);

// qemu host's ethernet address.
static uint8 host_mac[ETHADDR_LEN] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

static struct spinlock netlock;

void
netinit(void)
{
  initlock(&netlock, "netlock");
  initlock(&ports_lock, "sysnet");
}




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

//
// unbind(int port)
// release any resources previously created by bind(port);
// from now on UDP packets addressed to port should be dropped.
//
uint64
sys_unbind(void)
{
  //
  // Optional: Your code here.
  //

  return 0;
}

//
// recv(int dport, int *src, short *sport, char *buf, int maxlen)
// if there's a received UDP packet already queued that was
// addressed to dport, then return it.
// otherwise wait for such a packet.
//
// sets *src to the IP source address.
// sets *sport to the UDP source port.
// copies up to maxlen bytes of UDP payload to buf.
// returns the number of bytes copied,
// and -1 if there was an error.
//
// dport, *src, and *sport are host byte order.
// bind(dport) must previously have been called.
//
// 系统调用入口：recv(dport, *src, *sport, buf, maxlen)
// 返回实际拷贝的 payload 字节数；端口未 bind 或 copyout 失败返回 -1。
uint64
sys_recv(void)
{
  int     dport_arg;
  int     maxlen;
  uint64  user_src;        // 用户给的 int*
  uint64  user_sport;      // 用户给的 short*
  uint64  user_buf;        // 用户给的 char*

  // 1) 取 5 个参数
  argint(0, &dport_arg);
  argaddr(1, &user_src);
  argaddr(2, &user_sport);
  argaddr(3, &user_buf);
  argint(4, &maxlen);
  uint16 dport = (uint16) dport_arg;

  acquire(&ports_lock);

  // 2) 找端口表项
  int idx = -1;
  for (int i = 0; i < NPORTS; i++) {
    if (ports[i].used && ports[i].port == dport) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    // 用户没 bind 过这个端口：返回错误
    release(&ports_lock);
    return -1;
  }

  // 3) 队列空就睡，被唤醒后重新检查（while 不是 if！）
  while (ports[idx].head == 0) {
    sleep(&ports[idx], &ports_lock);
    // sleep 返回时会临时释放 ports_lock，被唤醒后自动重新 acquire
  }

  // 4) 取队首
  struct rx_pkt *pkt  = ports[idx].head;
  ports[idx].head     = pkt->next;
  ports[idx].count--;
  pkt->next           = 0;

  release(&ports_lock);     // 释放锁，之后的 copyout 在锁外做

  // 5) copyout 三样东西到用户
  uint32 sip   = pkt->raddr;
  uint16 sport = pkt->rport;

  // 5.1 源 IP（4 字节）
  if (copyout(myproc()->pagetable, user_src,
              (char*)&sip, sizeof(sip)) < 0)
    goto fail;

  // 5.2 源端口（2 字节）
  if (copyout(myproc()->pagetable, user_sport,
              (char*)&sport, sizeof(sport)) < 0)
    goto fail;

  // 5.3 payload：此时 pkt->buf + pkt->payload_off 指向 UDP payload 起点
  int n = pkt->payload_len;
  if (n > maxlen) n = maxlen;       // 用户 buf 不够长就截断
  if (copyout(myproc()->pagetable, user_buf,
              pkt->buf + pkt->payload_off, n) < 0)
    goto fail;

  // 6) 释放 rx_pkt 和它包装的 buf，返回实际拷贝字节数
  kfree(pkt->buf);
  kfree((char*)pkt);
  return n;

fail:
  kfree(pkt->buf);
  kfree((char*)pkt);
  return -1;
}

// This code is lifted from FreeBSD's ping.c, and is copyright by the Regents
// of the University of California.
static unsigned short
in_cksum(const unsigned char *addr, int len)
{
  int nleft = len;
  const unsigned short *w = (const unsigned short *)addr;
  unsigned int sum = 0;
  unsigned short answer = 0;

  /*
   * Our algorithm is simple, using a 32 bit accumulator (sum), we add
   * sequential 16 bit words to it, and at the end, fold back all the
   * carry bits from the top 16 bits into the lower 16 bits.
   */
  while (nleft > 1)  {
    sum += *w++;
    nleft -= 2;
  }

  /* mop up an odd byte, if necessary */
  if (nleft == 1) {
    *(unsigned char *)(&answer) = *(const unsigned char *)w;
    sum += answer;
  }

  /* add back carry outs from top 16 bits to low 16 bits */
  sum = (sum & 0xffff) + (sum >> 16);
  sum += (sum >> 16);
  /* guaranteed now that the lower 16 bits of sum are correct */

  answer = ~sum; /* truncate to 16 bits */
  return answer;
}

//
// send(int sport, int dst, int dport, char *buf, int len)
//
uint64
sys_send(void)
{
  struct proc *p = myproc();
  int sport;
  int dst;
  int dport;
  uint64 bufaddr;
  int len;

  argint(0, &sport);
  argint(1, &dst);
  argint(2, &dport);
  argaddr(3, &bufaddr);
  argint(4, &len);

  int total = len + sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp);
  if(total > PGSIZE)
    return -1;

  char *buf = kalloc();
  if(buf == 0){
    printf("sys_send: kalloc failed\n");
    return -1;
  }
  memset(buf, 0, PGSIZE);

  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, host_mac, ETHADDR_LEN);
  memmove(eth->shost, local_mac, ETHADDR_LEN);
  eth->type = htons(ETHTYPE_IP);

  struct ip *ip = (struct ip *)(eth + 1);
  ip->ip_vhl = 0x45; // version 4, header length 4*5
  ip->ip_tos = 0;
  ip->ip_len = htons(sizeof(struct ip) + sizeof(struct udp) + len);
  ip->ip_id = 0;
  ip->ip_off = 0;
  ip->ip_ttl = 100;
  ip->ip_p = IPPROTO_UDP;
  ip->ip_src = htonl(local_ip);
  ip->ip_dst = htonl(dst);
  ip->ip_sum = in_cksum((unsigned char *)ip, sizeof(*ip));

  struct udp *udp = (struct udp *)(ip + 1);
  udp->sport = htons(sport);
  udp->dport = htons(dport);
  udp->ulen = htons(len + sizeof(struct udp));

  char *payload = (char *)(udp + 1);
  if(copyin(p->pagetable, payload, bufaddr, len) < 0){
    kfree(buf);
    printf("send: copyin failed\n");
    return -1;
  }

  e1000_transmit(buf, total);

  return 0;
}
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

//
// send an ARP reply packet to tell qemu to map
// xv6's ip address to its ethernet address.
// this is the bare minimum needed to persuade
// qemu to send IP packets to xv6; the real ARP
// protocol is more complex.
//
void
arp_rx(char *inbuf)
{
  static int seen_arp = 0;

  if(seen_arp){
    kfree(inbuf);
    return;
  }
  printf("arp_rx: received an ARP packet\n");
  seen_arp = 1;

  struct eth *ineth = (struct eth *) inbuf;
  struct arp *inarp = (struct arp *) (ineth + 1);

  char *buf = kalloc();
  if(buf == 0)
    panic("send_arp_reply");
  
  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, ineth->shost, ETHADDR_LEN); // ethernet destination = query source
  memmove(eth->shost, local_mac, ETHADDR_LEN); // ethernet source = xv6's ethernet address
  eth->type = htons(ETHTYPE_ARP);

  struct arp *arp = (struct arp *)(eth + 1);
  arp->hrd = htons(ARP_HRD_ETHER);
  arp->pro = htons(ETHTYPE_IP);
  arp->hln = ETHADDR_LEN;
  arp->pln = sizeof(uint32);
  arp->op = htons(ARP_OP_REPLY);

  memmove(arp->sha, local_mac, ETHADDR_LEN);
  arp->sip = htonl(local_ip);
  memmove(arp->tha, ineth->shost, ETHADDR_LEN);
  arp->tip = inarp->sip;

  e1000_transmit(buf, sizeof(*eth) + sizeof(*arp));

  kfree(inbuf);
}

void
net_rx(char *buf, int len)
{
  struct eth *eth = (struct eth *) buf;

  if(len >= sizeof(struct eth) + sizeof(struct arp) &&
     ntohs(eth->type) == ETHTYPE_ARP){
    arp_rx(buf);
  } else if(len >= sizeof(struct eth) + sizeof(struct ip) &&
     ntohs(eth->type) == ETHTYPE_IP){
    ip_rx(buf, len);
  } else {
    kfree(buf);
  }
}
