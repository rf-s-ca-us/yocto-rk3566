// SPDX-License-Identifier: GPL-2.0-only
/*
 * RK3566 two-axis servo gimbal platform driver (/dev/gimbal).
 *
 * Consumes two hardware PWM channels ("pan" and "tilt") bound via Device Tree
 * and enforces mechanical angle limits in kernel space as the single source of
 * truth for both native tools and containerized ROS 2 nodes.
 */

#include <linux/fs.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/uaccess.h>

#include "gimbal.h"

struct gimbal_pwm_dev {
	struct device *dev;
	struct pwm_device *pwm_pan;
	struct pwm_device *pwm_tilt;
	struct miscdevice miscdev;
	struct mutex lock;

	u32 period_ns;
	u32 min_duty_ns;
	u32 max_duty_ns;
	s32 pan_min_mdeg;
	s32 pan_max_mdeg;
	s32 tilt_min_mdeg;
	s32 tilt_max_mdeg;
	bool pan_invert;
	bool tilt_invert;

	struct gimbal_angle cur;
};

static u64 gimbal_mdeg_to_duty_ns(const struct gimbal_pwm_dev *gdev,
				  s32 mdeg, bool invert)
{
	s64 eff = invert ? -((s64)mdeg) : (s64)mdeg;
	s64 span_ns = (s64)gdev->max_duty_ns - (s64)gdev->min_duty_ns;
	s64 shifted = eff + GIMBAL_SERVO_HALF_SPAN_MDEG;
	s64 offset = div_s64(shifted * span_ns,
			     2 * GIMBAL_SERVO_HALF_SPAN_MDEG);

	return (u64)clamp_t(s64, (s64)gdev->min_duty_ns + offset,
			    gdev->min_duty_ns, gdev->max_duty_ns);
}

static int gimbal_apply_pwm(struct pwm_device *pwm, u32 period_ns, u64 duty_ns)
{
	struct pwm_state state;

	pwm_init_state(pwm, &state);
	state.period = period_ns;
	state.duty_cycle = duty_ns;
	state.polarity = PWM_POLARITY_NORMAL;
	state.enabled = true;

	return pwm_apply_state(pwm, &state);
}

static int gimbal_set_angle_locked(struct gimbal_pwm_dev *gdev,
				   const struct gimbal_angle *ang)
{
	u64 pan_duty, tilt_duty;
	int ret;

	if (ang->pan_mdeg < gdev->pan_min_mdeg ||
	    ang->pan_mdeg > gdev->pan_max_mdeg ||
	    ang->tilt_mdeg < gdev->tilt_min_mdeg ||
	    ang->tilt_mdeg > gdev->tilt_max_mdeg)
		return -EINVAL;

	pan_duty = gimbal_mdeg_to_duty_ns(gdev, ang->pan_mdeg,
					  gdev->pan_invert);
	tilt_duty = gimbal_mdeg_to_duty_ns(gdev, ang->tilt_mdeg,
					   gdev->tilt_invert);

	ret = gimbal_apply_pwm(gdev->pwm_pan, gdev->period_ns, pan_duty);
	if (ret)
		return ret;

	ret = gimbal_apply_pwm(gdev->pwm_tilt, gdev->period_ns, tilt_duty);
	if (ret)
		return ret;

	gdev->cur = *ang;
	return 0;
}

static struct gimbal_pwm_dev *file_to_gimbal(struct file *filp)
{
	struct miscdevice *misc = filp->private_data;

	return container_of(misc, struct gimbal_pwm_dev, miscdev);
}

static long gimbal_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gimbal_pwm_dev *gdev = file_to_gimbal(filp);
	struct gimbal_angle ang;
	int ret;

	switch (cmd) {
	case GIMBAL_IOC_SET_ANGLE:
		if (copy_from_user(&ang, (void __user *)arg, sizeof(ang)))
			return -EFAULT;
		mutex_lock(&gdev->lock);
		ret = gimbal_set_angle_locked(gdev, &ang);
		mutex_unlock(&gdev->lock);
		return ret;

	case GIMBAL_IOC_GET_ANGLE:
		mutex_lock(&gdev->lock);
		ang = gdev->cur;
		mutex_unlock(&gdev->lock);
		if (copy_to_user((void __user *)arg, &ang, sizeof(ang)))
			return -EFAULT;
		return 0;

	case GIMBAL_IOC_CENTER:
		ang.pan_mdeg = 0;
		ang.tilt_mdeg = 0;
		mutex_lock(&gdev->lock);
		ret = gimbal_set_angle_locked(gdev, &ang);
		mutex_unlock(&gdev->lock);
		return ret;

	default:
		return -ENOTTY;
	}
}

static ssize_t gimbal_read(struct file *filp, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct gimbal_pwm_dev *gdev = file_to_gimbal(filp);
	char kbuf[48];
	int len;

	mutex_lock(&gdev->lock);
	len = scnprintf(kbuf, sizeof(kbuf), "%d %d\n",
			gdev->cur.pan_mdeg, gdev->cur.tilt_mdeg);
	mutex_unlock(&gdev->lock);

	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static ssize_t gimbal_write(struct file *filp, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct gimbal_pwm_dev *gdev = file_to_gimbal(filp);
	struct gimbal_angle ang;
	char kbuf[48];
	int ret;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	if (sscanf(kbuf, "%d %d", &ang.pan_mdeg, &ang.tilt_mdeg) != 2)
		return -EINVAL;

	mutex_lock(&gdev->lock);
	ret = gimbal_set_angle_locked(gdev, &ang);
	mutex_unlock(&gdev->lock);

	return ret ? ret : (ssize_t)count;
}

static const struct file_operations gimbal_fops = {
	.owner          = THIS_MODULE,
	.read           = gimbal_read,
	.write          = gimbal_write,
	.unlocked_ioctl = gimbal_ioctl,
	.llseek         = noop_llseek,
};

static int gimbal_pwm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gimbal_pwm_dev *gdev;
	struct gimbal_angle center = { .pan_mdeg = 0, .tilt_mdeg = 0 };
	int ret;

	gdev = devm_kzalloc(dev, sizeof(*gdev), GFP_KERNEL);
	if (!gdev)
		return -ENOMEM;

	gdev->dev = dev;
	mutex_init(&gdev->lock);

	gdev->pwm_pan = devm_pwm_get(dev, "pan");
	if (IS_ERR(gdev->pwm_pan))
		return dev_err_probe(dev, PTR_ERR(gdev->pwm_pan),
				     "failed to request pan PWM\n");

	gdev->pwm_tilt = devm_pwm_get(dev, "tilt");
	if (IS_ERR(gdev->pwm_tilt))
		return dev_err_probe(dev, PTR_ERR(gdev->pwm_tilt),
				     "failed to request tilt PWM\n");

	gdev->period_ns = GIMBAL_PWM_PERIOD_NS;
	gdev->min_duty_ns = GIMBAL_PWM_MIN_DUTY_NS;
	gdev->max_duty_ns = GIMBAL_PWM_MAX_DUTY_NS;
	gdev->pan_min_mdeg = GIMBAL_PAN_MIN_MDEG;
	gdev->pan_max_mdeg = GIMBAL_PAN_MAX_MDEG;
	gdev->tilt_min_mdeg = GIMBAL_TILT_MIN_MDEG;
	gdev->tilt_max_mdeg = GIMBAL_TILT_MAX_MDEG;

	of_property_read_u32(dev->of_node, "pwm-period-ns", &gdev->period_ns);
	of_property_read_u32(dev->of_node, "pwm-min-duty-ns",
			     &gdev->min_duty_ns);
	of_property_read_u32(dev->of_node, "pwm-max-duty-ns",
			     &gdev->max_duty_ns);
	of_property_read_s32(dev->of_node, "pan-min-mdeg", &gdev->pan_min_mdeg);
	of_property_read_s32(dev->of_node, "pan-max-mdeg", &gdev->pan_max_mdeg);
	of_property_read_s32(dev->of_node, "tilt-min-mdeg",
			     &gdev->tilt_min_mdeg);
	of_property_read_s32(dev->of_node, "tilt-max-mdeg",
			     &gdev->tilt_max_mdeg);
	gdev->pan_invert = of_property_read_bool(dev->of_node, "pan-invert");
	gdev->tilt_invert = of_property_read_bool(dev->of_node, "tilt-invert");

	if (gdev->min_duty_ns >= gdev->max_duty_ns ||
	    gdev->max_duty_ns > gdev->period_ns ||
	    gdev->pan_min_mdeg > 0 || gdev->pan_max_mdeg < 0 ||
	    gdev->tilt_min_mdeg > 0 || gdev->tilt_max_mdeg < 0)
		return dev_err_probe(dev, -EINVAL,
				     "invalid PWM or angle limit properties\n");

	ret = gimbal_set_angle_locked(gdev, &center);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to center gimbal on probe\n");

	gdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	gdev->miscdev.name = "gimbal";
	gdev->miscdev.fops = &gimbal_fops;
	gdev->miscdev.mode = 0660;

	ret = misc_register(&gdev->miscdev);
	if (ret) {
		pwm_disable(gdev->pwm_pan);
		pwm_disable(gdev->pwm_tilt);
		return dev_err_probe(dev, ret, "failed to register /dev/gimbal\n");
	}

	platform_set_drvdata(pdev, gdev);
	dev_info(dev, "registered /dev/gimbal (pan [%d,%d] tilt [%d,%d] mdeg)\n",
		 gdev->pan_min_mdeg, gdev->pan_max_mdeg,
		 gdev->tilt_min_mdeg, gdev->tilt_max_mdeg);
	return 0;
}

static int gimbal_pwm_remove(struct platform_device *pdev)
{
	struct gimbal_pwm_dev *gdev = platform_get_drvdata(pdev);

	misc_deregister(&gdev->miscdev);
	mutex_lock(&gdev->lock);
	pwm_disable(gdev->pwm_pan);
	pwm_disable(gdev->pwm_tilt);
	mutex_unlock(&gdev->lock);
	return 0;
}

static const struct of_device_id gimbal_pwm_of_match[] = {
	{ .compatible = "lubancat,gimbal-pwm" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, gimbal_pwm_of_match);

static struct platform_driver gimbal_pwm_driver = {
	.probe  = gimbal_pwm_probe,
	.remove = gimbal_pwm_remove,
	.driver = {
		.name           = "gimbal-pwm",
		.of_match_table = gimbal_pwm_of_match,
	},
};
module_platform_driver(gimbal_pwm_driver);

MODULE_AUTHOR("rf_s");
MODULE_DESCRIPTION("Two-axis hardware PWM servo gimbal driver for RK3566");
MODULE_LICENSE("GPL");
