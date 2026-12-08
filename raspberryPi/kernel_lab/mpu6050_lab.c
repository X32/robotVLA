// SPDX-License-Identifier: GPL-2.0
/*
 * mpu6050_lab.c —— 自写 MPU-6050 IIO 驱动（教学版, 内核 5.4 API）
 *
 * 数据接口(标准 IIO ABI):
 *   单点读:  cat /sys/bus/iio/devices/iio:device0/in_accel_x_raw ...
 *   流式读:  配好 trigger+buffer 后 cat /dev/iio:device0
 *
 * 初始化序列与 attitude.c mpu_open() 一致:
 *   ±8g / ±2000dps / DLPF=1(188Hz) / 1kHz —— 换量程三处同步纪律见项目 README,
 *   本驱动是"第四处": GYRO_CONFIG/ACCEL_CONFIG 与 SCALE 系数必须同改
 *
 * runtime PM(2026-10-31, 对照主线补齐): 无人使用 2s 自动 SLEEP、来用自动醒;
 *   单点读走 resume_and_get/put_autosuspend, 流式期间整段持有(buffer ops),
 *   remove 时芯片送回 SLEEP。主线同款: delay=2000ms, 醒后等 10ms 稳定
 */
#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/delay.h>
#include <linux/pm_runtime.h>
#include <linux/interrupt.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/buffer.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>

/* ---- 寄存器(仅本驱动用到的; 逐位详解见 docs/从I2C到姿态数据全链路.md §3) ---- */
#define REG_SMPLRT_DIV    0x19
#define REG_CONFIG        0x1A
#define REG_GYRO_CONFIG   0x1B
#define REG_ACCEL_CONFIG  0x1C
#define REG_INT_PIN_CFG   0x37   /* INT 引脚形态: 复位值 0x00 = 推挽/高有效/50µs 脉冲 */
#define REG_INT_ENABLE    0x38   /* 数据就绪门铃开关: bit0 = DATA_RDY_EN */
#define REG_ACCEL_XOUT_H  0x3B   /* 14 字节突发读起始: ax..az temp gx..gz */
#define REG_PWR_MGMT_1    0x6B
#define REG_WHO_AM_I      0x75   /* 正品应答 0x68 */

struct mpu6050_priv {
	struct i2c_client *client;
	struct iio_trigger *drdy_trig; /* INT 数据就绪硬件触发器(DT 声明中断才注册) */
	u8 raw[14];                    /* 最近一次突发读快照 */
};

/* 每通道在 14 字节块里的字节偏移 */
enum { OFF_AX = 0, OFF_AY = 2, OFF_AZ = 4, OFF_T = 6,
       OFF_GX = 8, OFF_GY = 10, OFF_GZ = 12 };

/* ---- 通道定义宏: accel / gyro 是"修饰通道"(x/y/z), temp 是普通通道 ---- */
#define MPU_ACCEL_CHAN(_off, _mod, _idx) {			\
	.type = IIO_ACCEL, .modified = 1, .channel2 = IIO_MOD_##_mod,	\
	.address = _off, .scan_index = _idx,				\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |		\
			      BIT(IIO_CHAN_INFO_SCALE),		\
	.scan_type = { .sign = 's', .realbits = 16,		\
		       .storagebits = 16, .endianness = IIO_LE },	\
}

#define MPU_GYRO_CHAN(_off, _mod, _idx) {			\
	.type = IIO_ANGL_VEL, .modified = 1, .channel2 = IIO_MOD_##_mod,\
	.address = _off, .scan_index = _idx,				\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |		\
			      BIT(IIO_CHAN_INFO_SCALE),		\
	.scan_type = { .sign = 's', .realbits = 16,		\
		       .storagebits = 16, .endianness = IIO_LE },	\
}

#define MPU_TEMP_CHAN(_off, _idx) {				\
	.type = IIO_TEMP,						\
	.address = _off, .scan_index = _idx,				\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |		\
			      BIT(IIO_CHAN_INFO_SCALE) |		\
			      BIT(IIO_CHAN_INFO_OFFSET),		\
	.scan_type = { .sign = 's', .realbits = 16,		\
		       .storagebits = 16, .endianness = IIO_LE },	\
}

/* scan_index 顺序决定 buffer 里每样本的字节布局(见 4.4 节) */
static const struct iio_chan_spec mpu_channels[] = {
	MPU_ACCEL_CHAN(OFF_AX, X, 0),   /* in_accel_x_raw   */
	MPU_ACCEL_CHAN(OFF_AY, Y, 1),   /* in_accel_y_raw   */
	MPU_ACCEL_CHAN(OFF_AZ, Z, 2),   /* in_accel_z_raw   */
	MPU_TEMP_CHAN(OFF_T, 3),        /* in_temp_raw      */
	MPU_GYRO_CHAN(OFF_GX, X, 4),    /* in_anglvel_x_raw */
	MPU_GYRO_CHAN(OFF_GY, Y, 5),    /* in_anglvel_y_raw */
	MPU_GYRO_CHAN(OFF_GZ, Z, 6),    /* in_anglvel_z_raw */
	IIO_CHAN_SOFT_TIMESTAMP(7),     /* buffer 尾部自动附加 8 字节时间戳 */
};

/* 一次事务读 14 字节(同一采样时刻的快照, 原子性见全链路文档 §4) */
static int mpu_read_block(struct mpu6050_priv *priv)
{
	int ret = i2c_smbus_read_i2c_block_data(priv->client,
			REG_ACCEL_XOUT_H, sizeof(priv->raw), priv->raw);
	if (ret < 0)
		return ret;
	return (ret == sizeof(priv->raw)) ? 0 : -EIO;
}

/* 高字节在前的大端 16 位补码, 手工拼装(smbus 返回的是字节数组) */
static s16 mpu_get_s16(const u8 *raw, int off)
{
	return (s16)((raw[off] << 8) | raw[off + 1]);
}

static int mpu_read_raw(struct iio_dev *indio_dev,
			struct iio_chan_spec const *chan,
			int *val, int *val2, long mask)
{
	struct mpu6050_priv *priv = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		/* buffer 模式启用期间禁止单点直读(会打乱扫描顺序) */
		ret = iio_device_claim_direct_mode(indio_dev);
		if (ret)
			return ret;
		/* 用前叫醒(可能睡在 SLEEP), 用后刷新 2s 闲置闹钟 */
		ret = pm_runtime_resume_and_get(&priv->client->dev);
		if (ret) {
			iio_device_release_direct_mode(indio_dev);
			return ret;
		}
		ret = mpu_read_block(priv);
		pm_runtime_mark_last_busy(&priv->client->dev);
		pm_runtime_put_autosuspend(&priv->client->dev);
		iio_device_release_direct_mode(indio_dev);
		if (ret)
			return ret;
		*val = mpu_get_s16(priv->raw, chan->address);
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		/* IIO 单位是 SI: accel=m/s², gyro=rad/s, temp=°C
		 * 系数与 ±8g/4096LSB/g、±2000dps/16.4LSB/dps 对应 */
		switch (chan->type) {
		case IIO_ACCEL:    /* 9.80665/4096 = 0.002394 m/s²/LSB */
			*val = 0; *val2 = 2394;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_ANGL_VEL: /* (π/180)/16.4 = 0.001064 rad/s/LSB */
			*val = 0; *val2 = 1064;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_TEMP:     /* datasheet: °C = raw/340 + 36.53 */
			*val = 0; *val2 = 2941;   /* 1/340 */
			return IIO_VAL_INT_PLUS_MICRO;
		default:
			return -EINVAL;
		}

	case IIO_CHAN_INFO_OFFSET:      /* 仅 temp: °C = (raw+12420)*0.002941 */
		*val = 12420;             /* 36.53 × 340 */
		return IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static const struct iio_info mpu_info = {
	.read_raw = mpu_read_raw,
};

/* ---- 触发采样: trigger 到点 → 内核线程里读芯片 → 推进 kfifo ---- */
static irqreturn_t mpu_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct mpu6050_priv *priv = iio_priv(indio_dev);
	/* 布局须与 scan_type 声明一致: 7×s16 + 2 字节对齐垫 + s64 时间戳 */
	struct {
		s16 ch[7];
		s64 ts;
	} __aligned(8) scan;

	if (mpu_read_block(priv) == 0) {
		int i;
		for (i = 0; i < 7; i++)
			scan.ch[i] = mpu_get_s16(priv->raw, i * 2);
		/* 时间戳用采样时刻的内核时钟, 不用 pf->timestamp:
		 * INT 模式走 iio_trigger_poll_chained(线程上下文), 该路径只调
		 * thread_fn 不调 primary(iio_pollfunc_store_time), pf->timestamp
		 * 恒为 0 → 所有帧时间戳相同 → 接收端 dt=0 丢帧(2026-10-30 实测)。
		 * iio_get_time_ns 两种触发源(INT/hrtimer)下都正确。 */
		iio_push_to_buffers_with_timestamp(indio_dev, &scan,
						   iio_get_time_ns(indio_dev));
	}
	iio_trigger_notify_done(indio_dev->trig);   /* 告诉 core: 本次采完了 */
	return IRQ_HANDLED;
}

/* ---- 流式期间的 PM 持有: buffer 开 = 芯片必醒, 不逐帧 get/put(1kHz 太费) ----
 * 顺序有讲究: 挂/摘触发器那步要写 INT_ENABLE(I2C), 必须趁芯片醒着 ——
 * 所以 postenable 先拿 PM 再挂触发, predisable 先摘触发再还 PM */
static int mpu_buffer_postenable(struct iio_dev *indio_dev)
{
	struct mpu6050_priv *priv = iio_priv(indio_dev);
	int ret = pm_runtime_resume_and_get(&priv->client->dev);

	if (ret)
		return ret;
	return iio_triggered_buffer_postenable(indio_dev);
}

static int mpu_buffer_predisable(struct iio_dev *indio_dev)
{
	struct mpu6050_priv *priv = iio_priv(indio_dev);
	int ret = iio_triggered_buffer_predisable(indio_dev);

	pm_runtime_mark_last_busy(&priv->client->dev);
	pm_runtime_put_autosuspend(&priv->client->dev);
	return ret;
}

static const struct iio_buffer_setup_ops mpu_buffer_ops = {
	.postenable = &mpu_buffer_postenable,
	.predisable = &mpu_buffer_predisable,
};

/* ---- INT 硬件触发: 芯片每次采样完成拉一个 50µs 高脉冲 → 门铃叫我们采 ----
 * 与 hrtimer 软件闹钟的区别: 脉冲和数据就绪硬件同步, 零抖动, 不占定时器 */

/* buffer 挂上/摘下触发器时 core 调这里: 开/关芯片侧门铃(空载时省 1kHz 中断) */
static int mpu_drdy_set_state(struct iio_trigger *trig, bool state)
{
	struct mpu6050_priv *priv = iio_trigger_get_drvdata(trig);
	return i2c_smbus_write_byte_data(priv->client, REG_INT_ENABLE,
					 state ? 0x01 : 0x00);
}

static const struct iio_trigger_ops mpu_drdy_ops = {
	.set_trigger_state = &mpu_drdy_set_state,
};

/* primary=NULL + IRQF_ONESHOT: 内核把 handler 强制放内核线程跑
 * (线程里才敢调会睡的 I2C/poll 链), p = 我们自己塞的触发器指针 */
static irqreturn_t mpu_drdy_thread(int irq, void *p)
{
	iio_trigger_poll_chained(p);    /* 直接调 buffer 的 mpu_trigger_handler */
	return IRQ_HANDLED;
}

/* ---- runtime PM 回调: 芯片级 SLEEP(主线 inv_mpu6050 同款思路) ----
 * SLEEP 期间采样引擎全停 → DRDY 不再出脉冲, 中断跟着静音(和
 * set_trigger_state 关门铃互为双保险); 寄存器配置在 SLEEP 下全保留 */
static int __maybe_unused mpu6050_runtime_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	dev_info(dev, "runtime suspend: 2s 无人用, 芯片进 SLEEP\n");
	/* SLEEP(bit6)=1 + CLKSEL=1: 只停引擎, 配置不动 */
	return i2c_smbus_write_byte_data(client, REG_PWR_MGMT_1, 0x41);
}

static int __maybe_unused mpu6050_runtime_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	int ret = i2c_smbus_write_byte_data(client, REG_PWR_MGMT_1, 0x01);

	if (ret == 0) {
		usleep_range(10000, 15000);   /* 手册 5-10ms 稳定期, 取富余 */
		dev_info(dev, "runtime resume: 芯片已唤醒\n");
	}
	return ret;
}

static const struct dev_pm_ops mpu6050_pm_ops = {
	SET_RUNTIME_PM_OPS(mpu6050_runtime_suspend, mpu6050_runtime_resume, NULL)
};

static int mpu6050_probe(struct i2c_client *client,
			 const struct i2c_device_id *id)
{
	struct iio_dev *indio_dev;
	struct mpu6050_priv *priv;
	int who, ret;

	/* ① 验芯片: 读 WHO_AM_I(0x75) */
	who = i2c_smbus_read_byte_data(client, REG_WHO_AM_I);
	if (who < 0)
		return who;                     /* 总线错误(接线/地址) */
	dev_info(&client->dev, "WHO_AM_I = 0x%02x\n", who);
	if (who != 0x68)
		dev_warn(&client->dev,
			 "WHO_AM_I != 0x68, 疑似克隆芯片, 继续尝试\n");

	/* ② 初始化: 与 attitude.c mpu_open() 同参数(全链路文档 §3.8) */
	ret = i2c_smbus_write_byte_data(client, REG_PWR_MGMT_1, 0x01);
	if (ret < 0) return ret;            /* 唤醒 + PLL 时钟 */
	msleep(100);                        /* 等振荡器稳定 */
	ret = i2c_smbus_write_byte_data(client, REG_SMPLRT_DIV, 0x00);
	if (ret < 0) return ret;            /* 不分频 → 1kHz */
	ret = i2c_smbus_write_byte_data(client, REG_CONFIG, 0x01);
	if (ret < 0) return ret;            /* DLPF=1, 188Hz 低通 */
	ret = i2c_smbus_write_byte_data(client, REG_GYRO_CONFIG, 0x18);
	if (ret < 0) return ret;            /* ±2000dps */
	ret = i2c_smbus_write_byte_data(client, REG_ACCEL_CONFIG, 0x10);
	if (ret < 0) return ret;            /* ±8g */

	/* ③ 分配 IIO 设备(devm_ 前缀 = 设备卸载时自动释放, 免手写去配) */
	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;
	priv = iio_priv(indio_dev);         /* 私有数据紧挨着 iio_dev 分配 */
	priv->client = client;
	i2c_set_clientdata(client, indio_dev);

	indio_dev->name         = "mpu6050-lab";
	indio_dev->dev.parent   = &client->dev;
	indio_dev->info         = &mpu_info;
	indio_dev->modes        = INDIO_DIRECT_MODE;
	indio_dev->channels     = mpu_channels;
	indio_dev->num_channels = ARRAY_SIZE(mpu_channels);

	/* ④ 触发 buffer: 触发器到点 → 回调读数入 kfifo(4.4 节启用) */
	ret = iio_triggered_buffer_setup(indio_dev, iio_pollfunc_store_time,
					 mpu_trigger_handler, &mpu_buffer_ops);
	if (ret) {
		dev_err(&client->dev, "buffer 初始化失败: %d\n", ret);
		return ret;
	}

	/* ④½ INT 硬件触发器: 设备树声明了 interrupts 才有 client->irq。
	 * 没声明也不报错——走 hrtimer 软件闹钟, 驱动两种触发源通吃 */
	if (client->irq > 0) {
		/* INT_PIN_CFG 显式落回 0x00: 推挽/高有效/50µs 脉冲(不复锁存),
		 * 下降沿=每个脉冲的结束沿 → 每样本恰好一次中断 */
		ret = i2c_smbus_write_byte_data(client, REG_INT_PIN_CFG, 0x00);
		if (ret < 0) return ret;

		/* 触发器名字 "%s-dev%d" 与主线 inv_mpu6050 同款: mpu6050-lab-dev0 */
		priv->drdy_trig = devm_iio_trigger_alloc(&client->dev,
				"%s-dev%d", indio_dev->name, indio_dev->id);
		if (!priv->drdy_trig)
			return -ENOMEM;
		priv->drdy_trig->dev.parent = &client->dev;
		priv->drdy_trig->ops = &mpu_drdy_ops;
		iio_trigger_set_drvdata(priv->drdy_trig, priv);

		ret = devm_iio_trigger_register(&client->dev, priv->drdy_trig);
		if (ret)
			return ret;

		ret = devm_request_threaded_irq(&client->dev, client->irq,
				NULL, mpu_drdy_thread,
				IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
				"mpu6050_lab_drdy", priv->drdy_trig);
		if (ret) {
			dev_err(&client->dev, "申请中断失败: %d\n", ret);
			return ret;
		}
		/* 默认触发源: 用户没写 current_trigger 时 buffer 使能就用它 */
		indio_dev->trig = iio_trigger_get(priv->drdy_trig);
		dev_info(&client->dev, "INT 数据就绪触发器已注册(irq=%d)\n",
			 client->irq);
	}

	/* ④¾ runtime PM 上户口: 2s 无人用自动睡(主线同款 delay), 先于
	 * iio_device_register —— 免得用户态在 PM 就绪前就摸到设备 */
	pm_runtime_use_autosuspend(&client->dev);
	pm_runtime_set_autosuspend_delay(&client->dev, 2000);
	pm_runtime_enable(&client->dev);
	pm_runtime_mark_last_busy(&client->dev);
	pm_request_autosuspend(&client->dev);   /* 开机闲 2s 就先睡第一觉 */

	/* ⑤ 注册: 从此刻起 /sys/bus/iio/devices/ 出现 iio:device0 */
	ret = iio_device_register(indio_dev);
	if (ret) {
		dev_err(&client->dev, "IIO 注册失败: %d\n", ret);
		pm_runtime_dont_use_autosuspend(&client->dev);
		pm_runtime_disable(&client->dev);
		iio_triggered_buffer_cleanup(indio_dev);
	}
	return ret;
}

static int mpu6050_remove(struct i2c_client *client)
{
	struct iio_dev *indio_dev = i2c_get_clientdata(client);

	/* 先拿住(防 remove 途中被 runtime PM 挂起), 再关掉 PM */
	pm_runtime_get_noresume(&client->dev);
	pm_runtime_dont_use_autosuspend(&client->dev);
	pm_runtime_disable(&client->dev);

	iio_device_unregister(indio_dev);
	iio_triggered_buffer_cleanup(indio_dev);
	/* 芯片送回 SLEEP: 驱动不在了别让它干烧(寄存器可读, i2cdetect 仍能探测) */
	i2c_smbus_write_byte_data(client, REG_PWR_MGMT_1, 0x41);
	return 0;
}

/* of_match_table 里的字符串 = 设备树节点 compatible 里的"暗号", 两边对上才 probe */
static const struct of_device_id mpu6050_of_match[] = {
	{ .compatible = "x32,mpu6050-lab" },
	{ }
};
MODULE_DEVICE_TABLE(of, mpu6050_of_match);

/* 非 DT 实例化(如用户态 i2c new_device)时的匹配表, 备用 */
static const struct i2c_device_id mpu6050_i2c_id[] = {
	{ "mpu6050-lab", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mpu6050_i2c_id);

static struct i2c_driver mpu6050_iio_driver = {
	.driver = {
		.name           = "mpu6050-lab",
		.of_match_table = mpu6050_of_match,
		.pm             = &mpu6050_pm_ops,
	},
	.probe  = mpu6050_probe,
	.remove = mpu6050_remove,
	.id_table = mpu6050_i2c_id,
};
module_i2c_driver(mpu6050_iio_driver);   /* 一行展开 init/exit 注册样板 */

MODULE_LICENSE("GPL");
MODULE_AUTHOR("x32");
MODULE_DESCRIPTION("MPU-6050 IIO 教学驱动");
