/* E1.2 1kHz 控制环抖动计量器（自包含单文件，无外部依赖）
 * 模拟 ACT 控制回路的节拍线程：TIMER_ABSTIME 绝对时刻 clock_nanosleep，
 * 1ms 周期；抖动 = 实际唤醒时刻 - 目标时刻（纯晚到量，μs）。
 * TIMER_ABSTIME 保证误差不逐周期累积（相对 sleep 会漂移）。
 * 用法: ./jitter_meter [-d 秒] [-m] [-c csv]
 *   -d 300   时长（秒）
 *   -m       mlockall 锁内存（组4 用）
 *   -c path  原始 CSV 落盘（seq,target_ns,wake_ns,jitter_us）
 * 输出: P50/95/99/99.9/max + 超限计数 + 直方图
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

#define PERIOD_US 1000

static volatile sig_atomic_t g_stop = 0;
static void on_int(int s) { (void)s; g_stop = 1; }

static uint64_t ns_now(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u32(const void *a, const void *b)
{
  const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
  int secs = 300, do_mlock = 0;
  const char *csv = NULL;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "-d") && i + 1 < argc)
      secs = atoi(argv[++i]);
    else if (!strcmp(argv[i], "-m"))
      do_mlock = 1;
    else if (!strcmp(argv[i], "-c") && i + 1 < argc)
      csv = argv[++i];
    else {
      fprintf(stderr, "usage: %s [-d sec] [-m] [-c csv]\n", argv[0]);
      return 1;
    }
  }

  if (do_mlock && mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
    perror("mlockall");

  const size_t cap = (size_t)secs * 1000 + 4096;
  uint32_t *jit = malloc(cap * sizeof(uint32_t));
  if (!jit) { perror("malloc"); return 1; }

  FILE *f = NULL;
  if (csv) {
    f = fopen(csv, "w");
    if (!f) { perror(csv); return 1; }
    setvbuf(f, NULL, _IOLBF, 4096); /* 行缓冲：被杀也保住已收数据 */
    fprintf(f, "seq,target_ns,wake_ns,jitter_us\n");
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_int;
  sigaction(SIGINT, &sa, NULL);

  printf("jitter_meter: %ds period=%dus mlock=%d csv=%s\n",
         secs, PERIOD_US, do_mlock, csv ? csv : "-");

  uint64_t target = ns_now() + 100000000ull; /* 100ms 预热再开表 */
  const uint64_t deadline = ns_now() + (uint64_t)secs * 1000000000ull;
  size_t n = 0;
  uint64_t seq = 0, early = 0;

  while (!g_stop) {
    struct timespec ts = { (time_t)(target / 1000000000ull),
                           (long)(target % 1000000000ull) };
    int r;
    do {
      r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    } while (r == EINTR && !g_stop); /* 信号打断就继续睡到原目标 */
    const uint64_t now = ns_now();
    int64_t d = (int64_t)(now - target);
    if (d < 0) { ++early; d = 0; } /* ABSTIME 下不应早醒，计一下防呆 */
    const uint32_t us = (uint32_t)(d / 1000);
    if (n < cap)
      jit[n++] = us;
    if (f)
      fprintf(f, "%lu,%lu,%lu,%u\n",
              (unsigned long)seq, target, now, us);
    ++seq;
    target += PERIOD_US * 1000;
    if (now >= deadline)
      break;
  }

  if (f)
    fclose(f);

  qsort(jit, n, sizeof(uint32_t), cmp_u32);
  printf("samples=%lu early=%lu\n", (unsigned long)n, (unsigned long)early);
  if (!n) { printf("no data\n"); return 1; }
  printf("P50 = %u us\n",    jit[(size_t)(n * 0.50)]);
  printf("P95 = %u us\n",    jit[(size_t)(n * 0.95)]);
  printf("P99 = %u us\n",    jit[(size_t)(n * 0.99)]);
  printf("P99.9 = %u us\n",  jit[(size_t)(n * 0.999)]);
  printf("max = %u us\n",    jit[n - 1]);

  size_t over100 = 0, over500 = 0, over1k = 0;
  for (size_t i = 0; i < n; ++i) {
    if (jit[i] > 100)  ++over100;
    if (jit[i] > 500)  ++over500;
    if (jit[i] > 1000) ++over1k;
  }
  printf(">100us: %lu (%.3f%%)  >500us: %lu (%.3f%%)  >1ms: %lu (%.3f%%)\n",
         (unsigned long)over100, 100.0 * over100 / n,
         (unsigned long)over500, 100.0 * over500 / n,
         (unsigned long)over1k,  100.0 * over1k  / n);

  /* 直方图（μs 分桶，10 桶细 + 3 桶粗） */
  size_t b[13] = { 0 };
  for (size_t i = 0; i < n; ++i) {
    const uint32_t v = jit[i];
    const size_t k = v < 100 ? v / 10
                   : v < 200 ? 10
                   : v < 500 ? 11 : 12;
    ++b[k];
  }
  printf("hist(us): 0-9:%lu 10-19:%lu 20-29:%lu 30-39:%lu 40-49:%lu "
         "50-59:%lu 60-69:%lu 70-79:%lu 80-89:%lu 90-99:%lu "
         "100-199:%lu 200-499:%lu >=500:%lu\n",
         b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
         b[8], b[9], b[10], b[11], b[12]);

  free(jit);
  return 0;
}
