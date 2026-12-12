#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#define PROC_NAME "tsulab"

static struct proc_dir_entry *proc_file;

static ssize_t procfile_read(struct file *file, char __user *buffer,
                             size_t buffer_length, loff_t *offset)
{
  char message[64];
  size_t length;

  if (*offset != 0)
    return 0;

  snprintf(message, sizeof(message), "Uptime: %lu seconds\n",
           (jiffies - INITIAL_JIFFIES) / HZ);
  length = min(strlen(message), buffer_length);

  if (copy_to_user(buffer, message, length))
    return -EFAULT;

  *offset += length;
  return length;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static const struct proc_ops proc_file_ops = {
  .proc_read = procfile_read,
};
#else
static const struct file_operations proc_file_ops = {
  .read = procfile_read,
};
#endif

static int __init tsulab_init(void)
{
  proc_file = proc_create(PROC_NAME, 0644, NULL, &proc_file_ops);
  if (!proc_file) {
    pr_err("Could not create /proc/%s\n", PROC_NAME);
    return -ENOMEM;
  }

  pr_info("Welcome to the Tomsk State University\n");
  return 0;
}

static void __exit tsulab_exit(void)
{
  proc_remove(proc_file);
  pr_info("Tomsk State University forever!\n");
}

module_init(tsulab_init);
module_exit(tsulab_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TSU lab: /proc/tsulab shows system uptime");
