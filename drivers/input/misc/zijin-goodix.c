// SPDX-License-Identifier: GPL-2.0-only
/* Zijin Goodix platform transport. No biometric data or authentication here. */
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <net/netlink.h>
#include <net/sock.h>

#define GF_ROUTE 25

/* One fixed, non-hotpluggable sensor. Serialize HAL restarts and ioctl. */
static DEFINE_MUTEX(gf_lock);
static struct sock *gf_sock;
static struct pid *gf_owner;
static u32 gf_port;
static int gf_reset, gf_irq;
static bool gf_enabled, gf_available, gf_online;
static atomic_t gf_opens, gf_resets, gf_events, gf_delivered, gf_subscriptions;

static void gf_subscribe(struct sk_buff *skb)
{
	if (!nlmsg_ok(nlmsg_hdr(skb), skb->len) || !NETLINK_CB(skb).portid)
		return;
	mutex_lock(&gf_lock);
	if (gf_online && gf_owner == task_tgid(current) &&
	    uid_eq(current_euid(), KUIDT_INIT(1000))) {
		WRITE_ONCE(gf_port, NETLINK_CB(skb).portid);
		atomic_inc(&gf_subscriptions);
	}
	mutex_unlock(&gf_lock);
}

static irqreturn_t gf_notify(int irq, void *cookie)
{
	struct sk_buff *skb;
	struct nlmsghdr *hdr;
	u32 port = READ_ONCE(gf_port);

	atomic_inc(&gf_events);
	if (!port)
		return IRQ_HANDLED;
	skb = nlmsg_new(32, GFP_KERNEL);
	if (!skb)
		return IRQ_HANDLED;
	hdr = nlmsg_put(skb, 0, 0, 0, 32, 0);
	if (!hdr) {
		kfree_skb(skb);
		return IRQ_HANDLED;
	}
	memset(nlmsg_data(hdr), 0, 32);
	*(u8 *)nlmsg_data(hdr) = 1; /* GF_NET_EVENT_IRQ */
	if (netlink_unicast(gf_sock, skb, port, MSG_DONTWAIT) >= 0)
		atomic_inc(&gf_delivered);
	return IRQ_HANDLED;
}

static void gf_mask(void)
{
	if (gf_enabled) {
		disable_irq(gf_irq);
		gf_enabled = false;
	}
}

static int gf_open(struct inode *inode, struct file *file)
{
	int ret;

	guard(mutex)(&gf_lock);
	if (!uid_eq(current_euid(), KUIDT_INIT(1000)))
		return -EACCES;
	if (!gf_online)
		return -ENODEV;
	if (gf_owner)
		return -EBUSY;
	ret = gpio_direction_output(gf_reset, 0);
	if (ret)
		return ret;
	gf_owner = get_pid(task_tgid(current));
	gf_available = true;
	atomic_inc(&gf_opens);
	return nonseekable_open(inode, file);
}

static int gf_release(struct inode *inode, struct file *file)
{
	guard(mutex)(&gf_lock);
	gf_mask();
	WRITE_ONCE(gf_port, 0);
	put_pid(gf_owner);
	gf_owner = NULL;
	gf_available = false;
	return 0;
}

static long gf_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	guard(mutex)(&gf_lock);
	if (!gf_online || task_tgid(current) != gf_owner)
		return -ENODEV;
	if (!gf_available && cmd != _IO('g', 7) && cmd != _IO('g', 8))
		return -ENODEV;
	switch (cmd) {
	case _IOR('g', 0, u8):
		return put_user((u8)GF_ROUTE, (u8 __user *)arg);
	case _IO('g', 2):
		gpio_set_value_cansleep(gf_reset, 0);
		usleep_range(3000, 3500);
		gpio_set_value_cansleep(gf_reset, 1);
		usleep_range(3000, 3500);
		atomic_inc(&gf_resets);
		return 0;
	case _IO('g', 3):
		if (!gf_enabled) {
			enable_irq(gf_irq);
			gf_enabled = true;
		}
		return 0;
	case _IO('g', 4):
		gf_mask();
		return 0;
	case _IO('g', 7):
		gf_available = true;
		return 0;
	case _IO('g', 8):
		gf_mask();
		gf_available = false;
		return 0;
	case _IO('g', 1):
	case _IOW('g', 5, u32):
	case _IO('g', 6):
	case _IO('g', 10):
	case _IO('g', 12):
	case _IOW('g', 13, u8[8]):
		/* As on the stock platform bus, no AP SPI clock or power GPIO. */
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations gf_ops = {
	.owner = THIS_MODULE,
	.open = gf_open,
	.release = gf_release,
	.unlocked_ioctl = gf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice gf_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "goodix_fp",
	.fops = &gf_ops,
	.mode = 0600,
};

static ssize_t transport_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	guard(mutex)(&gf_lock);
	return sysfs_emit(buf, "opens=%d resets=%d subscriptions=%d irqs=%d "
			  "delivered=%d open=%u enabled=%u\n",
			  atomic_read(&gf_opens), atomic_read(&gf_resets),
			  atomic_read(&gf_subscriptions), atomic_read(&gf_events),
			  atomic_read(&gf_delivered), !!gf_owner, gf_enabled);
}
static DEVICE_ATTR_RO(transport);

static bool gf_board(struct device_node *np)
{
	struct device_node *ctl, *rail;
	const char *model, *name;
	u32 reset[3], irq[3];
	bool ok;

	if (!np || !of_node_name_eq(np, "fingerprint_goodix") ||
	    of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325") ||
	    of_property_count_u32_elems(np, "goodix,gpio-reset") != 3 ||
	    of_property_count_u32_elems(np, "goodix,gpio-irq") != 3 ||
	    of_property_read_u32_array(np, "goodix,gpio-reset", reset, 3) ||
	    of_property_read_u32_array(np, "goodix,gpio-irq", irq, 3) ||
	    reset[0] != irq[0] || reset[1] != 43 || irq[1] != 34 || reset[2] || irq[2])
		return false;
	ctl = of_find_node_by_path("/soc/fingerprint_goodix");
	ok = ctl == np;
	of_node_put(ctl);
	if (!ok)
		return false;
	ctl = of_parse_phandle(np, "goodix,gpio-reset", 0);
	rail = of_parse_phandle(np, "l11c_vdd-supply", 0);
	ok = ctl && rail && of_device_is_compatible(ctl, "qcom,yupik-pinctrl") &&
	     !of_property_read_string(rail, "regulator-name", &name) &&
	     !strcmp(name, "pm8350c_l3");
	of_node_put(ctl);
	of_node_put(rail);
	return ok;
}

static int gf_probe(struct platform_device *pdev)
{
	struct netlink_kernel_cfg cfg = { .input = gf_subscribe };
	struct device *dev = &pdev->dev;
	int pin, ret;

	if (!gf_board(dev->of_node))
		return -ENODEV;
	ret = devm_regulator_get_enable_read_voltage(dev, "l11c_vdd");
	if (ret < 0)
		return dev_err_probe(dev, ret, "L3 enable\n");
	if (ret != 3200000)
		return -EINVAL;
	gf_reset = of_get_named_gpio(dev->of_node, "goodix,gpio-reset", 0);
	if (gf_reset < 0)
		return gf_reset;
	pin = of_get_named_gpio(dev->of_node, "goodix,gpio-irq", 0);
	if (pin < 0)
		return pin;
	ret = devm_gpio_request_one(dev, pin, GPIOF_IN, "goodix-irq");
	if (ret)
		return ret;
	gf_irq = gpio_to_irq(pin);
	if (gf_irq < 0)
		return gf_irq;
	ret = devm_request_threaded_irq(dev, gf_irq, NULL, gf_notify,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"zijin-goodix", dev);
	if (ret)
		return ret;
	ret = devm_gpio_request(dev, gf_reset, "goodix-reset");
	if (ret)
		return ret;
	ret = device_create_file(dev, &dev_attr_transport);
	if (ret)
		return ret;
	gf_sock = netlink_kernel_create(&init_net, GF_ROUTE, &cfg);
	if (!gf_sock) {
		ret = -EADDRINUSE;
		goto attr;
	}
	gf_misc.parent = dev;
	ret = misc_register(&gf_misc);
	if (ret) {
		netlink_kernel_release(gf_sock);
		goto attr;
	}
	mutex_lock(&gf_lock);
	gf_online = true;
	mutex_unlock(&gf_lock);
	dev_info(dev, "zj-goodix: transport ready, IRQ masked until HAL enable\n");
	return 0;
attr:
	device_remove_file(dev, &dev_attr_transport);
	return ret;
}

static void gf_remove(struct platform_device *pdev)
{
	misc_deregister(&gf_misc);
	mutex_lock(&gf_lock);
	gf_online = false;
	gf_mask();
	WRITE_ONCE(gf_port, 0);
	mutex_unlock(&gf_lock);
	netlink_kernel_release(gf_sock);
	device_remove_file(&pdev->dev, &dev_attr_transport);
}

static const struct of_device_id gf_match[] = {
	{ .compatible = "goodix,fingerprint" }, {}
};
static struct platform_driver gf_driver = {
	.driver = {
		.name = "zijin-goodix",
		.of_match_table = gf_match,
		.suppress_bind_attrs = true,
	},
	.probe = gf_probe,
	.remove = gf_remove,
};
builtin_platform_driver(gf_driver);
