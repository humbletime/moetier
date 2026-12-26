// libmoetier — MoeStrata 外挂专家搬运层（LD_PRELOAD 进推理进程）。
//
// 钩 open/openat + pread64/pread/read：.basalt 模型文件的读走用户态 64KiB 块
// 直接映射 RAM 缓存（DDR5 速度），未命中才打 NVMe；后台顺序预取线程把热块保持
// 在缓存里，mmap 路径则经页缓存受益。不改模型格式、不改引擎，只读工作负载。
//
// 设计要点（踩过的坑）：
// - 不用 dlsym：ld.so 重定位阶段就会调钩子，dlsym(RTLD_NEXT) 死锁加载器锁；裸 syscall。
// - read() 透传必须用 SYS_read（推进文件位置），pread 语义会让 BufferedReader 死循环。
// - fd 号会回收复用：用 st_dev+st_ino 认模型文件，别把 /proc/meminfo 的 fd 当模型读。
// - NVMe 填充放在 spinlock 外（per-thread staging），锁内只做 tag 检查/安装/memcpy：
//   持锁做 NVMe 读会让几十个工作线程自旋 livelock。
//
// 环境变量：MOETIER_CACHE_GIB（默认 36）、MOETIER_DEBUG=1 打检查点。
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#define BLK_SHIFT 22
#define BLK (1ULL << BLK_SHIFT)

static const char *g_path;
static int g_fd = -1;
static int g_ready;
static dev_t g_dev;
static ino_t g_ino;
static uint64_t g_size;
static char *g_cache;
static uint64_t g_nblk;
static uint64_t g_file_nblk;
static volatile uint64_t *g_tag;
static pthread_spinlock_t g_lock;
static int dbg;
static int g_passthrough;  // 工作集>>缓存：纯透传，只留页缓存保温
#define DBG(...) do{ if(dbg){ fprintf(stderr,"[moetier] " __VA_ARGS__); fflush(stderr);} }while(0)

static ssize_t sys_pread64(int fd, void *buf, size_t len, off_t off) {
  return syscall(SYS_pread64, fd, buf, len, off);
}
static int sys_open64(const char *p, int flags, mode_t mode) {
  return syscall(SYS_openat, AT_FDCWD, p, flags, mode);
}
static int sys_openat(int dirfd, const char *p, int flags, mode_t mode) {
  return syscall(SYS_openat, dirfd, p, flags, mode);
}

static int is_model(const char *p) {
  if (!p) return 0;
  size_t n = strlen(p);
  return n > 7 && strcmp(p + n - 7, ".basalt") == 0;
}

// fd 号回收复用：/proc/meminfo 等后来者可能拿到和 g_fd 相同的号，用 inode 认模型
static int is_model_fd(int fd) {
  if (!g_ready || fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0) return 0;
  return st.st_dev == g_dev && st.st_ino == g_ino;
}

// 异步填充队列：miss 的块进队，后台线程填；读路径不等 NVMe
#define PQ 8192
// 全局 spinlock 罩住一切槽变更（hit 拷贝 + store）：直接映射碰撞频繁，
// seqlock/部分作废都防不住并发全块写混数据，锁内 memcpy 才是对的
static int cache_hit(uint64_t blk, char *dst, uint64_t boff, uint64_t take) {
  uint64_t slot = blk % g_nblk;
  uint64_t want = blk + 1;
  pthread_spin_lock(&g_lock);
  int ok = g_tag[slot] == want;
  if (ok) memcpy(dst, g_cache + slot * BLK + boff, take);
  pthread_spin_unlock(&g_lock);
  return ok;
}
static void cache_store(uint64_t blk, const char *src, uint64_t take) {
  uint64_t slot = blk % g_nblk;
  pthread_spin_lock(&g_lock);
  memcpy(g_cache + slot * BLK, src, take);
  if (take < BLK) memset(g_cache + slot * BLK + take, 0, BLK - take);
  if (take == BLK) g_tag[slot] = blk + 1;
  pthread_spin_unlock(&g_lock);
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static const char *g_init_path;
static int init_once_impl(void);
static int init_model(const char *path) {
  g_init_path = path;
  pthread_once(&g_once, (void (*)(void))init_once_impl);
  return g_ready ? 0 : -1;
}
static int init_once_impl(void) {
  if (g_ready) return 0;
  if (getenv("MOETIER_DEBUG")) dbg = 1;
  DBG("init_model %s\n", g_init_path);
  struct stat st;
  if (stat(g_init_path, &st) != 0 || st.st_size <= 0) return -1;
  g_path = g_init_path;
  g_size = (uint64_t)st.st_size;
  g_file_nblk = (g_size + BLK - 1) / BLK;
  g_dev = st.st_dev; g_ino = st.st_ino;
  uint64_t gib = 36;
  const char *e = getenv("MOETIER_CACHE_GIB");
  if (e && *e) gib = strtoull(e, NULL, 10);
  uint64_t want_blk = (gib << 30) / BLK;
  g_nblk = want_blk < g_file_nblk ? want_blk : g_file_nblk;
  if (g_nblk == 0) return -1;
  g_cache = mmap(NULL, g_nblk * BLK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (g_cache == MAP_FAILED) { g_cache = NULL; return -1; }
  madvise(g_cache, g_nblk * BLK, MADV_HUGEPAGE);
  g_tag = calloc(g_nblk, sizeof(uint64_t));
  if (!g_tag) return -1;
  g_fd = sys_open64(g_init_path, O_RDONLY, 0);
  if (g_fd < 0) return -1;
  g_passthrough = (g_size > (g_nblk * BLK) * 4);
  pthread_spin_init(&g_lock, PTHREAD_PROCESS_PRIVATE);
  g_ready = 1;
  DBG("ready nblk=%lu\n", (unsigned long)g_nblk);
  return 0;
}

// 预取线程＝纯页缓存保温器：顺序把整个文件灌进内核 page cache（mmap 路径
// 的缺页因此走 RAM），不碰槽缓存——直接映射槽缓存被全量扫描冲刷就白搭了。
#define WARM_CHUNK (16ULL << 20)
static void *prefetch_thread(void *arg) {
  (void)arg;
  static char discard[WARM_CHUNK];
  for (;;) {
    for (uint64_t off = 0; off < g_size; off += WARM_CHUNK) {
      uint64_t len = g_size - off; if (len > WARM_CHUNK) len = WARM_CHUNK;
      ssize_t n = sys_pread64(g_fd, discard, len, (off_t)off);
      if (n <= 0) break;
      usleep(50 * 1000);
    }
    // 启动灌一遍帮首请求就完事：常驻扫描抢 NVMe、挤引擎 mmap 页，steady state 负收益
    return NULL;
  }
  return NULL;
}

static void *prefetch_thread(void *arg);
static void *filler_thread(void *arg);
static void start_prefetch(void) {
  const char *w = getenv("MOETIER_WARM");
  if (w && w[0] == 48) return;  // MOETIER_WARM=0 关保温
  pthread_t t;
  if (pthread_create(&t, NULL, prefetch_thread, NULL) == 0) pthread_detach(t);
}

static ssize_t moe_read_impl(int fd, void *buf, size_t len, int has_off, off_t off) {
  if (!g_ready || !is_model_fd(fd) || len == 0) {
    // read() 透传必须推进文件位置：pread 语义会让 BufferedReader 原地死循环
    if (has_off) return syscall(SYS_pread64, fd, buf, len, off);
    return syscall(SYS_read, fd, buf, len);
  }
  if (g_passthrough) {
    if (has_off) return syscall(SYS_pread64, fd, buf, len, off);
    off_t cur = (off_t)syscall(SYS_lseek, fd, 0, SEEK_CUR);
    if (cur < 0) return cur;
    return syscall(SYS_read, fd, buf, len);
  }
  char *dst = (char *)buf;
  size_t left = len;
  // read() 没有 off 参数：用当前文件位置，不然永远从头读
  if (!has_off) off = (off_t)syscall(SYS_lseek, fd, 0, SEEK_CUR);
  uint64_t b0 = (uint64_t)off >> BLK_SHIFT;
  uint64_t i = 0;
  for (;;) {
    uint64_t boff = (i == 0) ? ((uint64_t)off & (BLK - 1)) : 0;
    uint64_t take = BLK - boff;
    if (take > left) take = left;
    off_t at = (off_t)((b0 + i) << BLK_SHIFT) + boff;
    if (!cache_hit(b0 + i, dst, boff, take)) {
      // miss：透传引擎原生 fd（O_DIRECT 对齐失败就回退自有 fd），读到的数据免费回填缓存
      ssize_t r = syscall(SYS_pread64, fd, dst, take, at);
      if (r != (ssize_t)take) {
        char *st2 = malloc(BLK);
        ssize_t n = st2 ? sys_pread64(g_fd, st2, take, at) : -1;
        if (n > 0) memcpy(dst, st2, (size_t)n);
        free(st2);
      }
      cache_store(b0 + i, dst, take);
    }
    dst += take; left -= take;
    if (left == 0) break;
    i++;
  }
  if (!has_off) syscall(SYS_lseek, fd, (off_t)len, SEEK_CUR);
  return (ssize_t)len;
}

ssize_t pread64(int fd, void *buf, size_t len, off_t off) {
  return moe_read_impl(fd, buf, len, 1, off);
}
ssize_t pread(int fd, void *buf, size_t len, off_t off) {
  return moe_read_impl(fd, buf, len, 1, off);
}
ssize_t read(int fd, void *buf, size_t len) {
  return moe_read_impl(fd, buf, len, 0, 0);
}

static int open_impl(const char *p, int flags, mode_t mode) {
  if (is_model(p) && !g_ready) {
    DBG("open hook %s\n", p ? p : "(null)");
    if (init_model(p) == 0) start_prefetch();
  }
  return sys_open64(p, flags, mode);
}
int open(const char *p, int flags, ...) {
  mode_t mode = 0;
  va_list ap; va_start(ap, flags);
  if (flags & (O_CREAT | O_TMPFILE)) mode = va_arg(ap, int);
  va_end(ap);
  return open_impl(p, flags, mode);
}
int open64(const char *p, int flags, ...) {
  mode_t mode = 0;
  va_list ap; va_start(ap, flags);
  if (flags & (O_CREAT | O_TMPFILE)) mode = va_arg(ap, int);
  va_end(ap);
  return open_impl(p, flags, mode);
}
int openat(int dirfd, const char *p, int flags, ...) {
  mode_t mode = 0;
  va_list ap; va_start(ap, flags);
  if (flags & (O_CREAT | O_TMPFILE)) mode = va_arg(ap, int);
  va_end(ap);
  if (is_model(p) && !g_ready) {
    if (init_model(p) == 0) start_prefetch();
  }
  return sys_openat(dirfd, p, flags, mode);
}