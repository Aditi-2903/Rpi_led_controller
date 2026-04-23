#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/io.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Your Name");
MODULE_DESCRIPTION("Button speed to LED intensity driver");

#define DEVICE_NAME "project"
#define CLASS_NAME "project_class"

// GPIO pin definitions
#define LED1_GPIO 2
#define LED2_GPIO 18
#define BTN1_GPIO 17
#define BTN2_GPIO 27

// PWM period in nanoseconds (1ms)
#define PWM_PERIOD_NS 1000000

// Button poll period in nanoseconds (10ms)
#define BUTTON_POLL_NS 10000000

// Debounce time in nanoseconds (50ms)
#define DEBOUNCE_NS 50000000

// Circular buffer for press timestamps
#define MAX_PRESSES 100

// BCM2711 GPIO base address
#define GPIO_BASE 0xfe200000

// GPIO register offsets
#define GPFSEL0   0x00
#define GPSET0    0x1C
#define GPCLR0    0x28
#define GPLEV0    0x34

// Device variables
static int major_number;
static struct class *project_class = NULL;
static struct cdev project_cdev;

// Speed measurement - sliding window
static ktime_t press_timestamps[MAX_PRESSES];
static int press_buffer_head = 0;
static int press_buffer_count = 0;
static ktime_t last_press_time;
static int last_button = 0;
static int btn1_last_state = 1;
static int btn2_last_state = 1;
static int current_speed = 0;
static DEFINE_SPINLOCK(speed_lock);

// PWM variables
static int duty_cycle_led1 = 0;
static int duty_cycle_led2 = 0;
static DEFINE_SPINLOCK(pwm_lock);

// Hrtimers
static struct hrtimer pwm_timer;
static struct hrtimer button_timer;
static int pwm_state = 0;

// Memory-mapped GPIO registers
static void __iomem *gpio_base;

// GPIO functions
static void gpio_set_output(int gpio) {
    int reg = gpio / 10;
    int shift = (gpio % 10) * 3;
    u32 val = ioread32(gpio_base + GPFSEL0 + (reg * 4));
    val &= ~(7 << shift);
    val |= (1 << shift);
    iowrite32(val, gpio_base + GPFSEL0 + (reg * 4));
}

static void gpio_set_input(int gpio) {
    int reg = gpio / 10;
    int shift = (gpio % 10) * 3;
    u32 val = ioread32(gpio_base + GPFSEL0 + (reg * 4));
    val &= ~(7 << shift);
    iowrite32(val, gpio_base + GPFSEL0 + (reg * 4));
}

static void gpio_set_high(int gpio) {
    iowrite32(1 << gpio, gpio_base + GPSET0);
}

static void gpio_set_low(int gpio) {
    iowrite32(1 << gpio, gpio_base + GPCLR0);
}

static int gpio_read(int gpio) {
    return (ioread32(gpio_base + GPLEV0) >> gpio) & 1;
}

// File operations
static int device_open(struct inode *inode, struct file *file) {
    return 0;
}

static int device_release(struct inode *inode, struct file *file) {
    return 0;
}

static ssize_t device_read(struct file *filp, char __user *buffer, size_t len, loff_t *offset) {
    char msg[32];
    int msg_len;
    unsigned long flags;
    ktime_t now, cutoff;
    int i, idx, count_in_window;

    if (*offset > 0)
        return 0;

    now = ktime_get();
    cutoff = ktime_sub(now, ktime_set(10, 0));  // 10 seconds ago

    spin_lock_irqsave(&speed_lock, flags);

    // Count presses in last 10 seconds
    count_in_window = 0;
    for (i = 0; i < press_buffer_count; i++) {
        idx = (press_buffer_head - 1 - i + MAX_PRESSES) % MAX_PRESSES;
        if (ktime_compare(press_timestamps[idx], cutoff) > 0) {
            count_in_window++;
        } else {
            break;
        }
    }

    // Count presses in last 10 seconds
    count_in_window = 0;
    for (i = 0; i < press_buffer_count; i++) {
        idx = (press_buffer_head - 1 - i + MAX_PRESSES) % MAX_PRESSES;
        if (ktime_compare(press_timestamps[idx], cutoff) > 0) {
            count_in_window++;
        } else {
            break;
        }
    }

    current_speed = count_in_window;

    spin_unlock_irqrestore(&speed_lock, flags);

    msg_len = snprintf(msg, sizeof(msg), "%d\n", current_speed);

    if (len < msg_len)
        return -EINVAL;

    if (copy_to_user(buffer, msg, msg_len))
        return -EFAULT;

    *offset += msg_len;
    return msg_len;
}

static ssize_t device_write(struct file *filp, const char __user *buffer, size_t len, loff_t *offset) {
    char kbuf[64];
    int duty1, duty2;
    unsigned long flags;

    if (len >= sizeof(kbuf))
        return -EINVAL;

    if (copy_from_user(kbuf, buffer, len))
        return -EFAULT;

    kbuf[len] = '\0';

    if (sscanf(kbuf, "%d %d", &duty1, &duty2) != 2) {
        return -EINVAL;
    }

    if (duty1 < 0 || duty1 > 100 || duty2 < 0 || duty2 > 100) {
        return -EINVAL;
    }

    spin_lock_irqsave(&pwm_lock, flags);
    duty_cycle_led1 = duty1;
    duty_cycle_led2 = duty2;
    spin_unlock_irqrestore(&pwm_lock, flags);

    return len;

    }

static struct file_operations fops = {
    .open = device_open,
    .release = device_release,
    .read = device_read,
    .write = device_write,
};

// Button polling timer
static enum hrtimer_restart button_timer_callback(struct hrtimer *timer) {
    unsigned long flags;
    int btn1_state, btn2_state;
    ktime_t now = ktime_get();
    ktime_t elapsed;

    btn1_state = gpio_read(BTN1_GPIO);
    btn2_state = gpio_read(BTN2_GPIO);

    spin_lock_irqsave(&speed_lock, flags);

    // Detect P1 press
    if (btn1_last_state == 1 && btn1_state == 0) {
        elapsed = ktime_sub(now, last_press_time);
        if (ktime_to_ns(elapsed) > DEBOUNCE_NS) {
            if (last_button == 0 || last_button == 2) {
                 // Record timestamp in circular buffer
                press_timestamps[press_buffer_head] = now;
                press_buffer_head = (press_buffer_head + 1) % MAX_PRESSES;
                if (press_buffer_count < MAX_PRESSES)
                    press_buffer_count++;

                last_button = 1;
                last_press_time = now;
            }
        }
    }

    // Detect P2 press
    if (btn2_last_state == 1 && btn2_state == 0) {
        elapsed = ktime_sub(now, last_press_time);
        if (ktime_to_ns(elapsed) > DEBOUNCE_NS) {
            if (last_button == 1) {
                // Record timestamp
                press_timestamps[press_buffer_head] = now;
                press_buffer_head = (press_buffer_head + 1) % MAX_PRESSES;
                if (press_buffer_count < MAX_PRESSES)
                    press_buffer_count++;

                last_button = 2;
                last_press_time = now;
            }
        }
        }

    btn1_last_state = btn1_state;
    btn2_last_state = btn2_state;

    spin_unlock_irqrestore(&speed_lock, flags);

    hrtimer_forward_now(timer, ktime_set(0, BUTTON_POLL_NS));
    return HRTIMER_RESTART;
}

// PWM timer
static enum hrtimer_restart pwm_timer_callback(struct hrtimer *timer) {
    unsigned long flags;
    int duty1, duty2;

    spin_lock_irqsave(&pwm_lock, flags);
    duty1 = duty_cycle_led1;
    duty2 = duty_cycle_led2;
    spin_unlock_irqrestore(&pwm_lock, flags);

    if (pwm_state == 0) {
        if (duty1 > 0)
            gpio_set_high(LED1_GPIO);
        else
            gpio_set_low(LED1_GPIO);

         if (duty2 > 0)
            gpio_set_high(LED2_GPIO);
        else
            gpio_set_low(LED2_GPIO);

        pwm_state = 1;
        hrtimer_forward_now(timer, ktime_set(0, PWM_PERIOD_NS / 100));
    } else {
        if (pwm_state >= duty1) {
            gpio_set_low(LED1_GPIO);
        }

        if (pwm_state >= duty2) {
            gpio_set_low(LED2_GPIO);
        }

        pwm_state++;

        if (pwm_state >= 100) {
            pwm_state = 0;
        }

        hrtimer_forward_now(timer, ktime_set(0, PWM_PERIOD_NS / 100));
    }

    return HRTIMER_RESTART;
}

static int __init project_init(void) {
    dev_t dev;
    int ret;
    ktime_t ktime;

    printk(KERN_INFO "project: Initializing\n");

    gpio_base = ioremap(GPIO_BASE, 0xB4);
    if (!gpio_base) {
        return -ENOMEM;
    }

    gpio_set_output(LED1_GPIO);
    gpio_set_output(LED2_GPIO);
    gpio_set_input(BTN1_GPIO);
    gpio_set_input(BTN2_GPIO);

    gpio_set_low(LED1_GPIO);
    gpio_set_low(LED2_GPIO);

    ret = alloc_chrdev_region(&dev, 0, 1, DEVICE_NAME);
    if (ret < 0) {
        iounmap(gpio_base);
        return ret;
    }
    major_number = MAJOR(dev);

    project_class = class_create(CLASS_NAME);
    if (IS_ERR(project_class)) {
        unregister_chrdev_region(dev, 1);
        iounmap(gpio_base);
        return PTR_ERR(project_class);
    }

    if (IS_ERR(device_create(project_class, NULL, dev, NULL, DEVICE_NAME))) {
        class_destroy(project_class);
        unregister_chrdev_region(dev, 1);
        iounmap(gpio_base);
        return -1;
    }

    cdev_init(&project_cdev, &fops);
    project_cdev.owner = THIS_MODULE;

    ret = cdev_add(&project_cdev, dev, 1);
    if (ret < 0) {
        device_destroy(project_class, dev);
        class_destroy(project_class);
        unregister_chrdev_region(dev, 1);
        iounmap(gpio_base);
        return ret;
    }

    hrtimer_init(&pwm_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);

    pwm_timer.function = pwm_timer_callback;
    ktime = ktime_set(0, PWM_PERIOD_NS);
    hrtimer_start(&pwm_timer, ktime, HRTIMER_MODE_REL);

    hrtimer_init(&button_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    button_timer.function = button_timer_callback;
    ktime = ktime_set(0, BUTTON_POLL_NS);
    hrtimer_start(&button_timer, ktime, HRTIMER_MODE_REL);

    last_press_time = ktime_get();

    printk(KERN_INFO "project: Module loaded (major: %d)\n", major_number);
    printk(KERN_INFO "project: Sliding 10-second window speed tracking\n");
    return 0;
}

static void __exit project_exit(void) {
    dev_t dev = MKDEV(major_number, 0);

    hrtimer_cancel(&button_timer);
    hrtimer_cancel(&pwm_timer);

    gpio_set_low(LED1_GPIO);
    gpio_set_low(LED2_GPIO);

    iounmap(gpio_base);
    cdev_del(&project_cdev);
    device_destroy(project_class, dev);
    class_destroy(project_class);
    unregister_chrdev_region(dev, 1);

    printk(KERN_INFO "project: Module unloaded\n");
}

module_init(project_init);
module_exit(project_exit);