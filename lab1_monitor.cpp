#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <new>
#include <pthread.h>
#include <unistd.h>
#include <utility>

namespace {

class Event {
public:
  explicit Event(unsigned long number) : number_(number) {}
  Event(const Event&) = delete;
  Event& operator=(const Event&) = delete;
  unsigned long number() const { return number_; }

private:
  unsigned long number_;
};

class MutexLock {
public:
  explicit MutexLock(pthread_mutex_t& mutex) : mutex_(mutex) { pthread_mutex_lock(&mutex_); }
  ~MutexLock() { pthread_mutex_unlock(&mutex_); }
  MutexLock(const MutexLock&) = delete;
  MutexLock& operator=(const MutexLock&) = delete;

private:
  pthread_mutex_t& mutex_;
};

class Monitor {
public:
  Monitor() = default;
  Monitor(const Monitor&) = delete;
  Monitor& operator=(const Monitor&) = delete;

  ~Monitor() {
    pthread_cond_destroy(&condition_);
    pthread_mutex_destroy(&mutex_);
  }

  // false означает, что монитор остановлен и поставщику пора завершаться
  bool provide(unsigned long& next_number) {
    MutexLock lock(mutex_);
    if (stopping_) {
      return false;
    }
    if (event_) {
      return true;
    }
    event_.reset(new (std::nothrow) Event(next_number));
    if (!event_) {
      std::cerr << "Поставщик: не хватило памяти на событие" << std::endl;
      return true;
    }
    ++next_number;
    // Печать под мьютексом: потребитель не сможет напечатать "обработано" раньше
    std::cout << "Поставщик: отправил событие " << event_->number() << std::endl;
    pthread_cond_signal(&condition_);
    return true;
  }

  bool consume() {
    MutexLock lock(mutex_);
    while (!event_ && !stopping_) {
      pthread_cond_wait(&condition_, &mutex_);
    }
    if (!event_) {
      return false;
    }
    std::unique_ptr<Event> event = std::move(event_);
    std::cout << "Потребитель: обработал событие " << event->number() << std::endl;
    return true;
  }

  void stop() {
    MutexLock lock(mutex_);
    stopping_ = true;
    pthread_cond_broadcast(&condition_);
  }

private:
  pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t condition_ = PTHREAD_COND_INITIALIZER;
  std::unique_ptr<Event> event_;
  bool stopping_ = false;
};

void* producer(void* argument) {
  Monitor& monitor = *static_cast<Monitor*>(argument);
  unsigned long next_number = 1;
  do {
    sleep(1);
  } while (monitor.provide(next_number));
  return nullptr;
}

void* consumer(void* argument) {
  Monitor& monitor = *static_cast<Monitor*>(argument);
  while (monitor.consume()) {
  }
  return nullptr;
}

}

int main() {
  // Маска ставится до создания потоков, чтобы они её унаследовали
  // и сигнал завершения доставался только sigwait в main
  sigset_t stop_signals;
  sigemptyset(&stop_signals);
  sigaddset(&stop_signals, SIGINT);
  sigaddset(&stop_signals, SIGTERM);
  int error = pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);
  if (error != 0) {
    std::cerr << "pthread_sigmask: " << std::strerror(error) << std::endl;
    return EXIT_FAILURE;
  }

  Monitor monitor;
  pthread_t consumer_thread;
  pthread_t producer_thread;

  error = pthread_create(&consumer_thread, nullptr, consumer, &monitor);
  if (error != 0) {
    std::cerr << "pthread_create: " << std::strerror(error) << std::endl;
    return EXIT_FAILURE;
  }
  error = pthread_create(&producer_thread, nullptr, producer, &monitor);
  if (error != 0) {
    std::cerr << "pthread_create: " << std::strerror(error) << std::endl;
    monitor.stop();
    pthread_join(consumer_thread, nullptr);
    return EXIT_FAILURE;
  }

  int signal_number = 0;
  error = sigwait(&stop_signals, &signal_number);
  if (error != 0) {
    std::cerr << "sigwait: " << std::strerror(error) << std::endl;
  }

  monitor.stop();
  pthread_join(producer_thread, nullptr);
  pthread_join(consumer_thread, nullptr);
  std::cout << "Завершение работы" << std::endl;
  return error == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
