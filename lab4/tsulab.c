#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#define PROC_NAME "tsulab"
#define PROC_BUFFER_SIZE 1024
#define QUEUE_NAME "tsulab_queue"
#define QUEUE_MAX_ACTIVE 2
#define STAGE_MSECS 1000
#define MIN_JOBS 4
#define MAX_JOBS 6
#define MIN_STAGES 2
#define MAX_STAGES 5

enum lab_state {
  LAB_QUEUED,
  LAB_RUNNING,
  LAB_DONE,
  LAB_CANCELLED,
};

struct lab_work {
  struct work_struct work;
  unsigned int id;
  unsigned int stages;
  unsigned int completed;
  enum lab_state state;
  atomic_t cancel;
};

static struct workqueue_struct *queue;
static struct proc_dir_entry *proc_file;
static struct lab_work *jobs[MAX_JOBS];
static unsigned int job_count;
/* Защищает state и completed: их меняют рабочие потоки, а читает /proc */
static DEFINE_MUTEX(jobs_lock);

static void set_progress(struct lab_work *item, enum lab_state state,
                         unsigned int completed)
{
  mutex_lock(&jobs_lock);
  item->state = state;
  item->completed = completed;
  mutex_unlock(&jobs_lock);
}

static unsigned int random_in_range(unsigned int min, unsigned int max)
{
  unsigned int value;

  get_random_bytes(&value, sizeof(value));
  return min + value % (max - min + 1);
}

static void lab_work_handler(struct work_struct *work)
{
  struct lab_work *item = container_of(work, struct lab_work, work);
  unsigned int stage;

  set_progress(item, LAB_RUNNING, 0);
  pr_info("work %u: started, %u stages\n", item->id, item->stages);

  for (stage = 0; stage < item->stages; ++stage) {
    if (atomic_read(&item->cancel)) {
      set_progress(item, LAB_CANCELLED, stage);
      pr_info("work %u: cancelled after %u/%u stages\n", item->id, stage,
              item->stages);
      return;
    }
    pr_info("work %u: stage %u/%u\n", item->id, stage + 1, item->stages);
    msleep(STAGE_MSECS);
    set_progress(item, LAB_RUNNING, stage + 1);
  }

  set_progress(item, LAB_DONE, item->stages);
  pr_info("work %u: finished\n", item->id);
}

static ssize_t procfile_read(struct file *file, char __user *buffer,
                             size_t buffer_length, loff_t *offset)
{
  size_t used = 0;
  size_t length;
  char *text;
  unsigned int i;

  if (*offset != 0)
    return 0;

  text = kmalloc(PROC_BUFFER_SIZE, GFP_KERNEL);
  if (!text)
    return -ENOMEM;

  used += scnprintf(text + used, PROC_BUFFER_SIZE - used,
                    "queue %s: max_active %d, works %u\n", QUEUE_NAME,
                    QUEUE_MAX_ACTIVE, job_count);

  mutex_lock(&jobs_lock);
  for (i = 0; i < job_count; ++i) {
    const struct lab_work *item = jobs[i];
    unsigned int left = item->stages - item->completed;

    if (item->state == LAB_QUEUED)
      used += scnprintf(text + used, PROC_BUFFER_SIZE - used,
                        "work %u: waiting, %u stages, %u s left\n", item->id,
                        item->stages, left);
    else if (item->state == LAB_RUNNING)
      used += scnprintf(text + used, PROC_BUFFER_SIZE - used,
                        "work %u: running, stage %u/%u, %u s left\n",
                        item->id, item->completed + 1, item->stages, left);
    else
      used += scnprintf(text + used, PROC_BUFFER_SIZE - used,
                        "work %u: %s, %u/%u stages\n", item->id,
                        item->state == LAB_DONE ? "finished" : "cancelled",
                        item->completed, item->stages);
  }
  mutex_unlock(&jobs_lock);

  length = min(used, buffer_length);
  if (copy_to_user(buffer, text, length)) {
    kfree(text);
    return -EFAULT;
  }
  kfree(text);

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

static void stop_jobs(void)
{
  unsigned int finished = 0;
  unsigned int cancelled = 0;
  unsigned int not_started = 0;
  unsigned int i;

  for (i = 0; i < job_count; ++i)
    atomic_set(&jobs[i]->cancel, 1);

  /* С конца: ещё не начатые работы снимаются с очереди до того,
   * как освободившийся рабочий поток успеет их взять */
  for (i = job_count; i > 0; --i)
    cancel_work_sync(&jobs[i - 1]->work);

  if (queue) {
    flush_workqueue(queue);
    destroy_workqueue(queue);
    queue = NULL;
  }

  for (i = 0; i < job_count; ++i) {
    struct lab_work *item = jobs[i];

    if (item->state == LAB_DONE) {
      ++finished;
      pr_info("work %u: result: finished, %u/%u stages\n", item->id,
              item->completed, item->stages);
    } else if (item->state == LAB_CANCELLED) {
      ++cancelled;
      pr_info("work %u: result: cancelled, %u/%u stages\n", item->id,
              item->completed, item->stages);
    } else {
      ++not_started;
      pr_info("work %u: result: cancelled before start\n", item->id);
    }
    kfree(item);
    jobs[i] = NULL;
  }
  job_count = 0;

  pr_info("all works are over: finished %u, cancelled %u, not started %u\n",
          finished, cancelled, not_started);
}

static int __init tsulab_init(void)
{
  unsigned int count = random_in_range(MIN_JOBS, MAX_JOBS);
  unsigned int i;

  queue = alloc_workqueue(QUEUE_NAME, WQ_UNBOUND, QUEUE_MAX_ACTIVE);
  if (!queue) {
    pr_err("Could not create workqueue\n");
    return -ENOMEM;
  }

  pr_info("Welcome to the Tomsk State University\n");
  pr_info("queue %s: max_active %d, works %u\n", QUEUE_NAME,
          QUEUE_MAX_ACTIVE, count);

  for (i = 0; i < count; ++i) {
    struct lab_work *item = kzalloc(sizeof(*item), GFP_KERNEL);

    if (!item) {
      pr_err("Could not allocate work %u\n", i + 1);
      stop_jobs();
      return -ENOMEM;
    }
    item->id = i + 1;
    item->stages = random_in_range(MIN_STAGES, MAX_STAGES);
    atomic_set(&item->cancel, 0);
    INIT_WORK(&item->work, lab_work_handler);
    jobs[job_count++] = item;
    queue_work(queue, &item->work);
  }

  /* Файл появляется после заполнения jobs: до выгрузки массив не меняется */
  proc_file = proc_create(PROC_NAME, 0444, NULL, &proc_file_ops);
  if (!proc_file) {
    pr_err("Could not create /proc/%s\n", PROC_NAME);
    stop_jobs();
    return -ENOMEM;
  }

  return 0;
}

static void __exit tsulab_exit(void)
{
  /* Сначала файл: после proc_remove никто не читает освобождаемые работы */
  proc_remove(proc_file);
  stop_jobs();
  pr_info("Tomsk State University forever!\n");
}

module_init(tsulab_init);
module_exit(tsulab_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TSU lab: long works in a workqueue");
