// SPDX-License-Identifier: GPL-2.0
/*
 * hello_dev.c —— 最小可用的字符设备驱动（misc 框架）
 * 现象: insmod 后出现 /dev/hello，cat 它返回一句话，全程 dmesg 可见日志
 */
#include <linux/module.h>
#include <linux/miscdevice.h>   /* misc 框架: 免手动 mknod、免申请主设备号 */
#include <linux/fs.h>           /* file_operations */
#include <linux/uaccess.h>      /* copy_to_user */
#include <linux/init.h>

static const char msg[] = "hello, kernel world!\n";

static int hello_open(struct inode *inode, struct file *file)
{
	pr_info("hello_dev: open() 被调用\n");
	return 0;
}

/* 读回调: 把 msg 拷给用户缓冲。*ppos 记录"读到第几个字节"，
 * 这样 cat 这类"读到 EOF 为止"的工具才能正常结束 */
static ssize_t hello_read(struct file *file, char __user *buf,
			  size_t count, loff_t *ppos)
{
	size_t len = sizeof(msg) - 1;          /* 不含 '\0' */

	if (*ppos >= len)
		return 0;                       /* 读完了 → 用户态看到 EOF */
	if (count > len - *ppos)
		count = len - *ppos;
	if (copy_to_user(buf, msg + *ppos, count))  /* 内核→用户, 边界检查 */
		return -EFAULT;
	*ppos += count;
	return count;                         /* 返回本次读了多少字节 */
}

static int hello_release(struct inode *inode, struct file *file)
{
	pr_info("hello_dev: close() 被调用\n");
	return 0;
}

static const struct file_operations hello_fops = {
	.owner   = THIS_MODULE,
	.open    = hello_open,
	.read    = hello_read,
	.release = hello_release,
};

/* misc 框架: 一个 minor 号的小设备。misc_register 自动:
 * 1) 在 major=10 下分配 minor  2) 通过 devtmpfs 自动创建 /dev/hello */
static struct miscdevice hello_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "hello",             /* /dev/hello 的名字 */
	.fops  = &hello_fops,
};

static int __init hello_init(void)
{
	int ret = misc_register(&hello_misc);
	if (ret)
		pr_err("hello_dev: 注册失败 %d\n", ret);
	else
		pr_info("hello_dev: 加载成功, 设备 /dev/%s\n", hello_misc.name);
	return ret;
}

static void __exit hello_exit(void)
{
	misc_deregister(&hello_misc);
	pr_info("hello_dev: 卸载\n");
}

module_init(hello_init);
module_exit(hello_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("x32");
MODULE_DESCRIPTION("最小字符设备驱动示例");
