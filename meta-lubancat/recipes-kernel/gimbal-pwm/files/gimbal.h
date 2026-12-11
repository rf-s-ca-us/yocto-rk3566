/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_GIMBAL_H
#define _UAPI_GIMBAL_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Hard mechanical safety limits in millidegrees (1 deg = 1000 mdeg). */
#define GIMBAL_PAN_MIN_MDEG   (-75000)
#define GIMBAL_PAN_MAX_MDEG   (75000)
#define GIMBAL_TILT_MIN_MDEG  (-30000)
#define GIMBAL_TILT_MAX_MDEG  (45000)

/* Standard 50 Hz servo timing defaults in nanoseconds. */
#define GIMBAL_PWM_PERIOD_NS        20000000U
#define GIMBAL_PWM_MIN_DUTY_NS      500000U   /* -90 deg */
#define GIMBAL_PWM_CENTER_DUTY_NS   1500000U  /*   0 deg */
#define GIMBAL_PWM_MAX_DUTY_NS      2500000U  /* +90 deg */
#define GIMBAL_SERVO_HALF_SPAN_MDEG 90000

struct gimbal_angle {
	__s32 pan_mdeg;
	__s32 tilt_mdeg;
};

#define GIMBAL_IOC_MAGIC      'G'
#define GIMBAL_IOC_SET_ANGLE  _IOW(GIMBAL_IOC_MAGIC, 1, struct gimbal_angle)
#define GIMBAL_IOC_GET_ANGLE  _IOR(GIMBAL_IOC_MAGIC, 2, struct gimbal_angle)
#define GIMBAL_IOC_CENTER     _IO(GIMBAL_IOC_MAGIC, 3)

#endif /* _UAPI_GIMBAL_H */
