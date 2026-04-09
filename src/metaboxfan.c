#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/delay.h>
#include <linux/suspend.h>

#define FAN_DUTY_CMD                          0x99
#define FAN_PORT_AUTO_MODE                    0xFF

#define EC_TICKS_PER_MINUTE     1966080
#define CPU_FAN_SPEED_OFFSET_0  0xD0
#define CPU_FAN_SPEED_OFFSET_1  0xD1
#define GPU_FAN_SPEED_OFFSET_0  0xD2
#define GPU_FAN_SPEED_OFFSET_1  0xD3
#define GPU_FAN2_SPEED_OFFSET_0  0xD4
#define GPU_FAN2_SPEED_OFFSET_1  0xD5

/* EC temperature registers - common Clevo NB5x register map.
 * Override via module params if these don't match your board. */
#define CPU_TEMP_OFFSET_DEFAULT  0x07
#define GPU_TEMP_OFFSET_DEFAULT  0x0B

#define FAN_MAX_RPM_DEFAULT  5500

#define EC_SC 0x66
#define EC_DATA 0x62
#define IBF 1
#define OBF 0

#define MODVERS "1.0"

static int force_match = 0;
static uint8_t fan_count;
static uint8_t pwm_curr_value[3] = { -1, -1, -1 };
static uint8_t fan_auto[3] =       {  1,  1,  1 };

static struct delayed_work fan_keepalive_work;

static uint cpu_temp_reg = CPU_TEMP_OFFSET_DEFAULT;
static uint gpu_temp_reg = GPU_TEMP_OFFSET_DEFAULT;
static uint fan_max_rpm  = FAN_MAX_RPM_DEFAULT;

static const struct dmi_system_id clevo_dmi[] =
{
    { .matches = { DMI_MATCH(DMI_BOARD_NAME, "W35_37ET"), }, },
    { .matches = { DMI_MATCH(DMI_BOARD_NAME, "W350SS"), }, },
    { .matches = { DMI_MATCH(DMI_BOARD_NAME, "P170SM-A"), }, },
    { .matches = { DMI_MATCH(DMI_BOARD_NAME, "P65xHP"), }, },
    { .matches = { DMI_MATCH(DMI_BOARD_NAME, "L14xMU"), }, },
    { .matches = { DMI_MATCH(DMI_BOARD_NAME, "X56xWNx"), }, },
    {}
};
MODULE_DEVICE_TABLE(dmi, clevo_dmi);

static uint8_t get_fan_count(void)
{
    if( dmi_match(DMI_BOARD_NAME, "W35_37ET") ||
        dmi_match(DMI_BOARD_NAME, "W350SS"  ) || dmi_match(DMI_BOARD_NAME, "L14xMU")  )
        return 1;

    else if( dmi_match(DMI_BOARD_NAME, "P170SM") || dmi_match(DMI_BOARD_NAME, "X56xWNx"))
        return 2;

    else if( dmi_match(DMI_BOARD_NAME, "XXXXXXXX") ||
             dmi_match(DMI_BOARD_NAME, "XXXXXXXX") )
        return 3;

        else return 1;
}

static int ec_io_wait(const uint32_t port, const uint32_t flag, const char value) {
    uint8_t data = inb(port);
    int i = 0;
    while ((((data >> flag) & 0x1) != value) && (i++ < 100)) {
        udelay(1000);
        data = inb(port);
    }
    if (i >= 100) {
        pr_warn("wait_ec error on port 0x%x, data=0x%x, flag=0x%x, value=0x%x\n",
                port, data, flag, value);
        return -EIO;
    }
    return 0;
}

static int ec_io_do(const uint32_t cmd, const uint32_t port, const uint8_t value) {
    ec_io_wait(EC_SC, IBF, 0);
    outb(cmd, EC_SC);

    ec_io_wait(EC_SC, IBF, 0);
    outb(port, EC_DATA);

    ec_io_wait(EC_SC, IBF, 0);
    outb(value, EC_DATA);

    return ec_io_wait(EC_SC, IBF, 0);
}

static int fan_set_pwm(uint8_t value, uint8_t index)
{
    int ret;
    ret = ec_io_do(FAN_DUTY_CMD, index+1, value);
    if(ret != 0)
        return ret;
    pwm_curr_value[index] = value;
    fan_auto[index] = 0;
    return 0;
}

static int fan_auto_mode(uint8_t index)
{
    if(fan_auto[index] == 0) {
        /* Do not send FAN_PORT_AUTO_MODE (0xFF) — on X56xWNx this corrupts
         * the CPU fan EC state and prevents subsequent manual commands from
         * working until the module is reloaded. Just reset our state; the EC
         * hardware thermal algorithm resumes control automatically. */
        fan_auto[index] = 1;
        pwm_curr_value[index] = -1;
    }
    return 0;
}

static umode_t clevo_hwmon_is_visible(const void *data, enum hwmon_sensor_types type, u32 attr, int channel)
{
    if(type == hwmon_fan) {
        switch (attr) {
        case hwmon_fan_input:
        case hwmon_fan_max:
        case hwmon_fan_label:
            return S_IRUGO;
        default:
            return 0;
        }
    }
    else if(type == hwmon_pwm) {
        switch (attr) {
        case hwmon_pwm_input:
        case hwmon_pwm_enable:
            return (S_IRUGO | S_IWUSR);
        default:
            return 0;
        }
    }
    else if(type == hwmon_temp) {
        switch (attr) {
        case hwmon_temp_input:
        case hwmon_temp_label:
            return S_IRUGO;
        default:
            return 0;
        }
    }
    return -EINVAL;
}

static int clevo_hwmon_read(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, long *val)
{
    if(type == hwmon_fan)
    {
        u8 fan_data[2];
        int ec_ticks_per_rotation = 0;
        if(channel == 0) {
            ec_read(CPU_FAN_SPEED_OFFSET_0, &fan_data[0]);
            ec_read(CPU_FAN_SPEED_OFFSET_1, &fan_data[1]);
        }
        else if(channel == 1) {
            ec_read(GPU_FAN_SPEED_OFFSET_0, &fan_data[0]);
            ec_read(GPU_FAN_SPEED_OFFSET_1, &fan_data[1]);
        }
        else if(channel == 2) {
            ec_read(GPU_FAN2_SPEED_OFFSET_0, &fan_data[0]);
            ec_read(GPU_FAN2_SPEED_OFFSET_1, &fan_data[1]);
        }
        if (attr == hwmon_fan_max) {
            *val = fan_max_rpm;
            return 0;
        }
        ec_ticks_per_rotation = (fan_data[0]<<8)|(fan_data[1]);
        if (ec_ticks_per_rotation == 0)
            *val = 0;
        else
            *val = (EC_TICKS_PER_MINUTE/ec_ticks_per_rotation);
        return 0;
    }
    else if(type == hwmon_pwm)
    {
        if(attr == hwmon_pwm_input) {
            *val = pwm_curr_value[channel];
            return 0;
        }
        else if(attr == hwmon_pwm_enable) {
            if(fan_auto[channel] == 1)
                *val = 2;
            else
                *val = 1;
            return 0;
        }
        else return -EOPNOTSUPP;
    }
    else if(type == hwmon_temp)
    {
        if(attr == hwmon_temp_input) {
            u8 temp_raw = 0;
            if(channel == 0)
                ec_read(cpu_temp_reg, &temp_raw);
            else if(channel == 1)
                ec_read(gpu_temp_reg, &temp_raw);
            else if(channel == 2)
                ec_read(gpu_temp_reg + 2, &temp_raw);
            *val = (long)temp_raw * 1000; /* EC gives degrees C, hwmon wants millidegrees */
            return 0;
        }
        else return -EOPNOTSUPP;
    }
    return -EOPNOTSUPP;
}

static int clevo_hwmon_read_label(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, const char **str)
{
    if(type == hwmon_fan && attr == hwmon_fan_label) {
        if     (channel == 0) *str = "cpu fan";
        else if(channel == 1) *str = "gpu fan 1";
        else if(channel == 2) *str = "gpu fan 2";
        return 0;
    }
    /* Temp labels must match fan labels for TCC matchLabels() to pair them */
    else if(type == hwmon_temp && attr == hwmon_temp_label) {
        if     (channel == 0) *str = "cpu fan";
        else if(channel == 1) *str = "gpu fan 1";
        else if(channel == 2) *str = "gpu fan 2";
        return 0;
    }
    else return -EOPNOTSUPP;
}

static int clevo_hwmon_write(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, long val)
{
    if(type == hwmon_pwm)
    {
        if(attr == hwmon_pwm_input)
        {
            if(fan_auto[channel] == 0)
                return fan_set_pwm(val, channel);
            else return -EOPNOTSUPP;
        }
        else if(attr == hwmon_pwm_enable)
        {
             if(val == 1)
                 fan_auto[channel] = 0;
             else if(val == 2 || val == 0)
                return fan_auto_mode(channel);
            return 0;
        }
        else return -EOPNOTSUPP;
    }
    return -EOPNOTSUPP;
}

/* Keepalive: some EC firmware times out manual fan control and reverts to auto.
 * Re-send the current PWM every 2 seconds to prevent that. */
static void fan_keepalive(struct work_struct *work)
{
    uint8_t i;
    for (i = 0; i < fan_count; i++) {
        if (fan_auto[i] == 0 && pwm_curr_value[i] != (uint8_t)-1)
            ec_io_do(FAN_DUTY_CMD, i+1, pwm_curr_value[i]);
    }
    schedule_delayed_work(&fan_keepalive_work, HZ * 2);
}

static int clevo_pm_handler(struct notifier_block *nbp, unsigned long event_type, void *p)
{
    switch (event_type) {
        case PM_POST_HIBERNATION:
        case PM_POST_SUSPEND:
        case PM_POST_RESTORE:
        {
            int8_t i;
            for(i=0; i<fan_count;i++) {
                if(fan_auto[i] == 0)
                    fan_set_pwm(pwm_curr_value[i], i);
            }
        }
    }
    return 0;
}

static struct notifier_block nb = {
    .notifier_call = &clevo_pm_handler
};

static const struct hwmon_ops clevo_hwmon_ops = {
    .is_visible = clevo_hwmon_is_visible,
    .read = clevo_hwmon_read,
    .read_string = clevo_hwmon_read_label,
    .write = clevo_hwmon_write,
};

/* 1-fan board: 1 fan + 1 pwm + 1 temp */
static const struct hwmon_channel_info *clevo_hwmon_info[] = {
    HWMON_CHANNEL_INFO(fan,
        HWMON_F_LABEL | HWMON_F_INPUT | HWMON_F_MAX),
    HWMON_CHANNEL_INFO(pwm,
        HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
    HWMON_CHANNEL_INFO(temp,
        HWMON_T_LABEL | HWMON_T_INPUT),
    NULL
};
/* 2-fan board: 2 fans + 2 pwm + 2 temp */
static const struct hwmon_channel_info *clevo_hwmon_info2[] = {
    HWMON_CHANNEL_INFO(fan,
        HWMON_F_LABEL | HWMON_F_INPUT | HWMON_F_MAX,
        HWMON_F_LABEL | HWMON_F_INPUT | HWMON_F_MAX),
    HWMON_CHANNEL_INFO(pwm,
        HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
        HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
    HWMON_CHANNEL_INFO(temp,
        HWMON_T_LABEL | HWMON_T_INPUT,
        HWMON_T_LABEL | HWMON_T_INPUT),
    NULL
};
/* 3-fan board: 3 fans + 3 pwm + 3 temp */
static const struct hwmon_channel_info *clevo_hwmon_info3[] = {
    HWMON_CHANNEL_INFO(fan,
        HWMON_F_LABEL | HWMON_F_INPUT | HWMON_F_MAX,
        HWMON_F_LABEL | HWMON_F_INPUT | HWMON_F_MAX,
        HWMON_F_LABEL | HWMON_F_INPUT | HWMON_F_MAX),
    HWMON_CHANNEL_INFO(pwm,
        HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
        HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
        HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
    HWMON_CHANNEL_INFO(temp,
        HWMON_T_LABEL | HWMON_T_INPUT,
        HWMON_T_LABEL | HWMON_T_INPUT,
        HWMON_T_LABEL | HWMON_T_INPUT),
    NULL
};
static const struct hwmon_chip_info clevo_hwmon_chip_info = {
    .ops = &clevo_hwmon_ops,
    .info = clevo_hwmon_info,
};
static const struct hwmon_chip_info clevo_hwmon_chip_info2 = {
    .ops = &clevo_hwmon_ops,
    .info = clevo_hwmon_info2,
};
static const struct hwmon_chip_info clevo_hwmon_chip_info3 = {
    .ops = &clevo_hwmon_ops,
    .info = clevo_hwmon_info3,
};

/* ------------------------------------------------------------
 * Platform device sysfs attributes for TCC fan control.
 * TCC reads/writes fan PWM via /sys/bus/platform/devices/tuxedo_fan_control/
 * using fanX_pwm and fanX_pwm_enable attribute names.
 * ------------------------------------------------------------ */

static ssize_t fan1_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", (int)(uint8_t)pwm_curr_value[0]);
}
static ssize_t fan1_pwm_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    long val;
    if (kstrtol(buf, 10, &val) || val < 0 || val > 255)
        return -EINVAL;
    fan_set_pwm((uint8_t)val, 0);
    return count;
}
static DEVICE_ATTR_RW(fan1_pwm);

static ssize_t fan1_pwm_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", fan_auto[0] ? 2 : 1);
}
static ssize_t fan1_pwm_enable_store(struct device *dev, struct device_attribute *attr,
                                      const char *buf, size_t count)
{
    long val;
    if (kstrtol(buf, 10, &val))
        return -EINVAL;
    if (val == 1)
        fan_auto[0] = 0;
    else if (val == 0 || val == 2)
        fan_auto_mode(0);
    return count;
}
static DEVICE_ATTR_RW(fan1_pwm_enable);

static ssize_t fan2_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", (int)(uint8_t)pwm_curr_value[1]);
}
static ssize_t fan2_pwm_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    long val;
    if (kstrtol(buf, 10, &val) || val < 0 || val > 255)
        return -EINVAL;
    fan_set_pwm((uint8_t)val, 1);
    return count;
}
static DEVICE_ATTR_RW(fan2_pwm);

static ssize_t fan2_pwm_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", fan_auto[1] ? 2 : 1);
}
static ssize_t fan2_pwm_enable_store(struct device *dev, struct device_attribute *attr,
                                      const char *buf, size_t count)
{
    long val;
    if (kstrtol(buf, 10, &val))
        return -EINVAL;
    if (val == 1)
        fan_auto[1] = 0;
    else if (val == 0 || val == 2)
        fan_auto_mode(1);
    return count;
}
static DEVICE_ATTR_RW(fan2_pwm_enable);

static ssize_t fan3_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", (int)(uint8_t)pwm_curr_value[2]);
}
static ssize_t fan3_pwm_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    long val;
    if (kstrtol(buf, 10, &val) || val < 0 || val > 255)
        return -EINVAL;
    fan_set_pwm((uint8_t)val, 2);
    return count;
}
static DEVICE_ATTR_RW(fan3_pwm);

static ssize_t fan3_pwm_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", fan_auto[2] ? 2 : 1);
}
static ssize_t fan3_pwm_enable_store(struct device *dev, struct device_attribute *attr,
                                      const char *buf, size_t count)
{
    long val;
    if (kstrtol(buf, 10, &val))
        return -EINVAL;
    if (val == 1)
        fan_auto[2] = 0;
    else if (val == 0 || val == 2)
        fan_auto_mode(2);
    return count;
}
static DEVICE_ATTR_RW(fan3_pwm_enable);

static struct platform_driver clevo_platdrv = {
    .driver = {
        .name = "tuxedo_fan_control",
    },
};

static int __init clevo_platform_probe(struct platform_device *pdev)
{
    struct device *hwmon_dev;
    fan_count = force_match;
    if(fan_count == 0)
        fan_count = get_fan_count();
    pr_info("assuming %d FAN(s) to control\n", fan_count);
    pr_info("CPU temp EC reg: 0x%02x, GPU temp EC reg: 0x%02x, fan max RPM: %u\n", cpu_temp_reg, gpu_temp_reg, fan_max_rpm);

    if(fan_count == 1)
        hwmon_dev =
        devm_hwmon_device_register_with_info(&pdev->dev,
        "tuxedo", NULL, &clevo_hwmon_chip_info, NULL);
    else if(fan_count == 2)
        hwmon_dev =
        devm_hwmon_device_register_with_info(&pdev->dev,
        "tuxedo", NULL, &clevo_hwmon_chip_info2, NULL);
    else if(fan_count == 3)
        hwmon_dev =
        devm_hwmon_device_register_with_info(&pdev->dev,
        "tuxedo", NULL, &clevo_hwmon_chip_info3, NULL);
    else
        return -ENODEV;

    if (IS_ERR(hwmon_dev))
        return PTR_ERR(hwmon_dev);

    device_create_file(&pdev->dev, &dev_attr_fan1_pwm);
    device_create_file(&pdev->dev, &dev_attr_fan1_pwm_enable);
    if (fan_count >= 2) {
        device_create_file(&pdev->dev, &dev_attr_fan2_pwm);
        device_create_file(&pdev->dev, &dev_attr_fan2_pwm_enable);
    }
    if (fan_count >= 3) {
        device_create_file(&pdev->dev, &dev_attr_fan3_pwm);
        device_create_file(&pdev->dev, &dev_attr_fan3_pwm_enable);
    }

    INIT_DELAYED_WORK(&fan_keepalive_work, fan_keepalive);
    schedule_delayed_work(&fan_keepalive_work, HZ * 2);

    return 0;
}

static struct platform_device *clevo_platdvc;

static int __init metaboxfan_init(void)
{
    acpi_handle ec_handle;
if(strncmp(dmi_get_system_info(DMI_BOARD_VENDOR), "IT Channel Pty Ltd", 18) != 0 &&
   strncmp(dmi_get_system_info(DMI_BOARD_VENDOR), "Notebook", 8) != 0)
    return -ENODEV;
    if (!dmi_first_match(clevo_dmi) && force_match == 0)
        return -ENODEV;

    ec_handle = ec_get_handle();
    if (!ec_handle)
        return -ENODEV;

    pr_info("Found CLEVO %s, creating hwmon interfaces\n", dmi_get_system_info(DMI_BOARD_NAME));
    clevo_platdvc = platform_create_bundle(&clevo_platdrv, clevo_platform_probe, NULL, 0, NULL, 0);
    register_pm_notifier(&nb);

    return PTR_ERR_OR_ZERO(clevo_platdvc);
}

static void __exit metaboxfan_exit(void)
{
    uint8_t i;
    cancel_delayed_work_sync(&fan_keepalive_work);
    for(i=0; i<fan_count;i++) {
        if(fan_auto[i] == 0) {
            fan_auto_mode(i);
            pr_info("Setting Fan auto mode(FAN_%d)\n", i);
        }
    }
    pr_info("exiting module\n");
    platform_device_unregister(clevo_platdvc);
    platform_driver_unregister(&clevo_platdrv);
    unregister_pm_notifier(&nb);
}

module_init(metaboxfan_init);
module_exit(metaboxfan_exit);

MODULE_AUTHOR("simopil");
MODULE_DESCRIPTION("Fan control module for Clevo mainboards");
MODULE_LICENSE("GPL");
MODULE_VERSION(MODVERS);

MODULE_PARM_DESC(force_match, "Force loading despite not-matching mainboard - set number of fans");
module_param(force_match, int, 0600);

MODULE_PARM_DESC(cpu_temp_reg, "EC register for CPU temperature (default 0xB0)");
module_param(cpu_temp_reg, uint, 0644);

MODULE_PARM_DESC(gpu_temp_reg, "EC register for GPU temperature (default 0x0B)");
module_param(gpu_temp_reg, uint, 0644);

MODULE_PARM_DESC(fan_max_rpm, "Maximum fan RPM for speed percentage calculation (default 5500)");
module_param(fan_max_rpm, uint, 0644);
