/*
 * iio_udp_bridge.c —— IIO 数据流 → IMU2 UDP 包桥接(官方 inv / 自写 mpu6050_lab 通吃)
 *
 * 架构(C 版, 与 iio_udp_bridge.py 等价):
 *   MPU-6050 --触发器(INT 硬件或 hrtimer)--> 内核驱动 kfifo --/dev/iio:deviceX-->
 *       本程序 --UDP 30B IMU2 包--> 本机 cube_view(模式A: 校准+互补滤波+3D渲染)
 *
 * 帧布局不写死: 启动时从 /sys/bus/iio/devices/iio:deviceX/scan_elements 读出
 * 各使能通道的 scan_index/字节序/存储槽, 按扫描顺序自动拼出帧格式——
 *   官方 inv-mpu6050: 6 通道无 temp, 芯片原生大端, 24B/帧
 *   自写 mpu6050_lab: 7 通道含 temp, 小端,        24B/帧
 * 实测踩坑: 官方驱动全按小端解会把静止加计解成 ~6g 的乱码——这就是自动化
 * 字节序识别要消灭的那类事故。
 *
 * 用法(板上, /dev/iio:device0 为 root-only):
 *   sudo ./iio_udp_bridge [IP[:PORT]] [设备]     # 缺省 192.168.4.12:7778
 *
 * 前置(buffer 数据已就位, 见指南 §4.5, 以自写驱动为例):
 *   sudo modprobe industrialio-triggered-buffer && sudo insmod mpu6050_lab.ko
 *   echo mpu6050-lab-dev0 | sudo tee .../trigger/current_trigger
 *   scan_elements 下各通道 _en 写 1; echo 1 | sudo tee buffer/enable
 *   echo monotonic | sudo tee .../current_timestamp_clock   # 免 NTP 跳变
 *   ⚠️ buffer 开着没人读会攒 512 帧旧账, 跑桥前先关/开一次 buffer 清干净
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define DEV_DEFAULT   "/dev/iio:device0"
#define IP_DEFAULT    "192.168.4.12"
#define PORT_DEFAULT  7778

#define MAX_CH        16     /* scan_elements 通道上限 */
#define SAMPLE_MAX    64     /* 单帧字节数上限(防御) */
#define BURST         64     /* 单次 read() 请求的样本数上限 */

#define MAGIC_IMU2    0x32554D49u   /* "IMU2" 小端, 与 attitude.c/cube_view.c 一致 */

/* IMU2 原始包 30B, 小端 packed, 与 cube_view.c 接收端逐字段一致 */
struct __attribute__((packed)) pkt_raw {
	uint32_t magic;
	uint32_t seq;
	uint64_t t_us;    /* 距首样本的微秒数(内核时间戳换算) */
	int16_t  v[7];    /* ax ay az temp gx gy gz 原始计数 */
};

/* ---- 帧布局描述(启动时从 sysfs 自动识别) ---- */
struct scan_ch {
	char     name[32];
	int      index;        /* scan_index: 帧内通道顺序 */
	int      be;           /* 1 = 大端 */
	int      storagebits;  /* 存储槽宽(16/32/64) */
	int      shift;        /* 有效位右移 */
	int      off;          /* 帧内字节偏移(按槽宽对齐排位) */
	int      pkt;          /* 映射到 pkt.v[] 下标; -1 = 不进包 */
	int      is_ts;        /* 时间戳通道 */
};
struct layout {
	struct scan_ch ch[MAX_CH];
	int nch;
	int stride;           /* 一帧总字节数 */
	int ts_off;           /* 时间戳偏移, <0 = 没开 */
};

static volatile sig_atomic_t g_run = 1;

static void on_sig(int sig)
{
	(void)sig;
	g_run = 0;
}

static int sysfs_int(const char *path, int *out)
{
	FILE *f = fopen(path, "r");
	int v;

	if (!f)
		return -1;
	if (fscanf(f, "%d", &v) != 1) {
		fclose(f);
		return -1;
	}
	fclose(f);
	*out = v;
	return 0;
}

static int sysfs_str(const char *path, char *buf, size_t n)
{
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	if (!fgets(buf, (int)n, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return 0;
}

/* 通道名 → IMU2 包 v[] 下标; -1 = 包里没有(跳过) */
static int pkt_slot(const char *name)
{
	static const char *map[7] = { "in_accel_x", "in_accel_y", "in_accel_z",
				      "in_temp", "in_anglvel_x",
				      "in_anglvel_y", "in_anglvel_z" };
	int i;

	for (i = 0; i < 7; i++)
		if (!strcmp(name, map[i]))
			return i;
	return -1;
}

/* devnode(/dev/iio:device0) → sysfs 目录, 读 scan_elements 自动拼帧格式 */
static int discover(const char *devnode, struct layout *L)
{
	char dir[512], path[640];
	const char *base;
	DIR *d;
	struct dirent *e;
	int i, j, off;

	memset(L, 0, sizeof *L);
	L->ts_off = -1;

	base = strrchr(devnode, '/');
	base = base ? base + 1 : devnode;
	snprintf(dir, sizeof dir, "/sys/bus/iio/devices/%s/scan_elements", base);

	d = opendir(dir);
	if (!d) {
		fprintf(stderr, "opendir %s: %s\n(该驱动带扫描 buffer 吗?)\n",
			dir, strerror(errno));
		return -1;
	}
	while ((e = readdir(d))) {
		char name[32], type[64], *slash;
		size_t len;
		int enabled, idx, stor, shift, be, p;
		struct scan_ch *c;

		len = strlen(e->d_name);
		if (len < 6 || strcmp(e->d_name + len - 5, "_type"))
			continue;                    /* 只认 *_type 文件 */
		snprintf(name, sizeof name, "%.*s", (int)(len - 5), e->d_name);

		snprintf(path, sizeof path, "%s/%s_en", dir, name);
		if (sysfs_int(path, &enabled) || !enabled)
			continue;                    /* 没开的通道不占帧内位置 */
		snprintf(path, sizeof path, "%s/%s_index", dir, name);
		if (sysfs_int(path, &idx))
			continue;
		snprintf(path, sizeof path, "%s/%s_type", dir, name);
		if (sysfs_str(path, type, sizeof type))
			continue;
		/* type 形如 "be:s16/16>>0": 字节序:有效位/存储位>>移位 */
		be = (strncmp(type, "be:", 3) == 0);
		slash = strchr(type, '/');
		if (!slash || sscanf(slash + 1, "%d>>%d", &stor, &shift) != 2) {
			fprintf(stderr, "警告: type 解析失败 %s = %s\n", name, type);
			continue;
		}

		if (L->nch >= MAX_CH)
			continue;
		c = &L->ch[L->nch++];
		snprintf(c->name, sizeof c->name, "%s", name);
		c->index = idx;
		c->be = be;
		c->storagebits = stor;
		c->shift = shift;
		c->is_ts = !strcmp(name, "in_timestamp");
		p = pkt_slot(name);
		c->pkt = c->is_ts ? -1 : p;
	}
	closedir(d);

	if (L->nch == 0) {
		fprintf(stderr, "错误: %s 里没有已使能通道, 先把 *_en 写 1\n", dir);
		return -1;
	}
	/* 按 scan_index 排序(插入排序, n≤16) */
	for (i = 1; i < L->nch; i++) {
		struct scan_ch t = L->ch[i];

		for (j = i; j > 0 && L->ch[j - 1].index > t.index; j--)
			L->ch[j] = L->ch[j - 1];
		L->ch[j] = t;
	}
	/* 排位: IIO 规则 = 每通道起点按自身存储槽宽对齐 */
	off = 0;
	for (i = 0; i < L->nch; i++) {
		int align = L->ch[i].storagebits / 8;

		off = (off + align - 1) & ~(align - 1);
		L->ch[i].off = off;
		off += align;
		if (L->ch[i].is_ts)
			L->ts_off = L->ch[i].off;
	}
	L->stride = off;
	if (L->stride > SAMPLE_MAX) {
		fprintf(stderr, "错误: 帧大 %dB 超上限 %d\n", L->stride, SAMPLE_MAX);
		return -1;
	}
	if (L->ts_off < 0) {
		fprintf(stderr, "错误: 时间戳通道未使能(in_timestamp_en), 桥接需要它\n");
		return -1;
	}
	return 0;
}

/* 从存储槽里拆 s16: 按声明的字节序读, 右移掉垫底位 */
static int16_t ch_read(const struct scan_ch *c, const uint8_t *b)
{
	uint32_t u;

	if (c->storagebits == 16)
		u = c->be ? ((uint32_t)b[0] << 8) | b[1]
			  : ((uint32_t)b[1] << 8) | b[0];
	else if (c->storagebits == 32)
		u = c->be ? ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]
			  : ((uint32_t)b[3] << 24) | (b[2] << 16) | (b[1] << 8) | b[0];
	else
		u = 0;
	return (int16_t)(u >> c->shift);
}

/* 一帧 → 7 通道原始计数 + 时间戳; 包里没有的通道(temp)保持 0 */
static void parse_frame(const struct layout *L, const uint8_t *b,
			int16_t v[7], uint64_t *ts_ns)
{
	int i;

	for (i = 0; i < 7; i++)
		v[i] = 0;
	for (i = 0; i < L->nch; i++) {
		const struct scan_ch *c = &L->ch[i];

		if (c->is_ts) {
			const uint8_t *p = b + c->off;
			uint64_t t = 0;
			int k;

			for (k = 0; k < 8; k++)   /* 按声明的字节序拼 s64 */
				t |= (uint64_t)p[c->be ? 7 - k : k] << (8 * k);
			*ts_ns = t >> c->shift;
		} else if (c->pkt >= 0) {
			v[c->pkt] = ch_read(c, b + c->off);
		}
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"用法: sudo %s [IP|IP:PORT|PORT] [设备]\n"
		"  IP[:PORT]  cube_view 所在主机(端口也可单独作一个参数)\n"
		"            缺省 %s:%d\n"
		"  设备       IIO 字符设备, 缺省 %s\n"
		"  帧格式自动识别(官方大端/自写小端通吃), 前置见文件头注释\n",
		prog, IP_DEFAULT, PORT_DEFAULT, DEV_DEFAULT);
}

int main(int argc, char **argv)
{
	const char *ip = IP_DEFAULT;
	int port = PORT_DEFAULT;
	const char *dev = DEV_DEFAULT;
	int fd, sock, i;
	struct sockaddr_in dst;
	struct layout L;
	uint8_t buf[SAMPLE_MAX * BURST];
	struct pkt_raw pkt;
	uint32_t seq = 0;
	uint64_t t0_ns = 0, sent = 0;
	ssize_t n;

	for (i = 1; i < argc; i++) {
		char *colon, *p;

		if (!strcmp(argv[i], "-h")) {
			usage(argv[0]);
			return 0;
		}
		if (argv[i][0] == '/') {          /* 位置参数: 设备节点 */
			dev = argv[i];
			continue;
		}
		/* 纯数字参数 = 端口(支持 "IP PORT" 分开写) */
		for (p = argv[i]; *p; p++)
			if (*p < '0' || *p > '9')
				break;
		if (p != argv[i] && *p == '\0') {
			port = atoi(argv[i]);
			continue;
		}
		ip = argv[i];                     /* 位置参数: IP 或 IP:PORT */
		colon = strchr(argv[i], ':');
		if (colon) {
			*colon = '\0';
			port = atoi(colon + 1);
		}
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	fd = open(dev, O_RDONLY);
	if (fd < 0) {
		perror(dev);
		fprintf(stderr, "提示: 需 root, 且先 buffer/enable=1\n");
		return 1;
	}
	if (discover(dev, &L)) {
		close(fd);
		return 1;
	}

	printf("== IIO→UDP 桥接: %s → %s:%d (Ctrl-C 停止)\n", dev, ip, port);
	printf("   帧布局(自动识别): stride=%dB", L.stride);
	for (i = 0; i < L.nch; i++) {
		struct scan_ch *c = &L.ch[i];

		printf(" | %s(%s%u)@%d", c->name,
		       c->is_ts ? "ts" : (c->pkt >= 0 ? "" : "跳过"),
		       c->storagebits, c->off);
	}
	printf("\n");

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		perror("socket");
		close(fd);
		return 1;
	}
	memset(&dst, 0, sizeof dst);
	dst.sin_family = AF_INET;
	dst.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &dst.sin_addr) != 1) {
		fprintf(stderr, "错误: 无效 IP '%s'\n", ip);
		close(fd);
		close(sock);
		return 1;
	}

	while (g_run) {
		int16_t ch[7];

		n = read(fd, buf, sizeof buf);    /* 阻塞: 有样本才返回 */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			perror("read");
			break;
		}
		for (i = 0; i + L.stride <= (int)n; i += L.stride) {
			uint64_t ts_ns = 0;   /* discover 已保证帧里有时间戳 */

			parse_frame(&L, buf + i, ch, &ts_ns);
			memcpy(pkt.v, ch, sizeof pkt.v);   /* packed 成员不取址 */
			if (sent == 0)
				t0_ns = ts_ns;        /* 首样本 = t_us 零点 */
			pkt.magic = MAGIC_IMU2;
			pkt.seq = seq;
			pkt.t_us = (ts_ns - t0_ns) / 1000;
			if (sendto(sock, &pkt, sizeof pkt, 0,
				   (struct sockaddr *)&dst, sizeof dst) < 0)
				perror("sendto");
			seq++;
			sent++;
			if (sent % 200 == 0)
				printf("  已发 %lu 包\n", (unsigned long)sent);
		}
	}

	printf("\n== 结束: 共 %lu 包\n", (unsigned long)sent);
	close(fd);
	close(sock);
	return 0;
}
