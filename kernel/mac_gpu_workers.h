// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <new>
#include <pthread.h>
#include <unistd.h>

namespace idroid::mac_gpu {

// One connection can stay open for the entire desktop session. Only
// dispatch to an already waiting worker. Queuing behind a busy client
// could deadlock a second connection needed to complete its GPU work.
class Workers {
 public:
  using Serve = void (*)(int);
  using Create = decltype(&pthread_create);
  struct Counts {
    unsigned accepted{}, spawned{}, reused{}, failed{}, live{}, peak{}, waiting{};
  };
  explicit Workers(Serve serve, Create create = pthread_create,
                   std::chrono::milliseconds keep = std::chrono::milliseconds(750))
      : serve_(serve), create_(create), keep_(keep) {}

  // Takes ownership even on error. The listener survives a temporary
  // thread limit and never serves a blocking request on the accept loop.
  int submit(int fd) {
    std::unique_lock<std::mutex> lock(mutex_);
    ++counts_.accepted;
    if (pending_ < counts_.waiting) {
      queue_[(head_+pending_)%capacity] = fd;
      ++pending_;
      ++counts_.reused;
      ready_.notify_one();
      return 0;
    }
    auto* job = new (std::nothrow) Job{this, fd};
    int rc = job ? start(job) : ENOMEM;
    if (rc) {
      ++counts_.failed;
      delete job;
      lock.unlock();
      close(fd);
      return rc;
    }
    ++counts_.spawned;
    if (++counts_.live > counts_.peak) counts_.peak = counts_.live;
    return 0;
  }

  Counts counts() {
    std::lock_guard<std::mutex> lock(mutex_);
    return counts_;
  }

 private:
  static constexpr unsigned capacity = 4;
  struct Job { Workers* pool; int fd; };
  int start(Job* job) {
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) return rc;
    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t worker;
    if (!rc) rc = create_(&worker, &attr, run, job);
    pthread_attr_destroy(&attr);
    return rc;
  }
  static void* run(void* data) {
    const auto job = *static_cast<Job*>(data);
    delete static_cast<Job*>(data);
    job.pool->loop(job.fd);
    return nullptr;
  }
  void loop(int fd) {
    for (;;) {
      serve_(fd);  // closes fd, including on protocol failure
      std::unique_lock<std::mutex> lock(mutex_);
      if (counts_.waiting < capacity) {
        ++counts_.waiting;
        const bool available = ready_.wait_for(lock, keep_, [this]{ return pending_ != 0; });
        --counts_.waiting;
        if (available) {
          fd = queue_[head_];
          head_ = (head_+1)%capacity;
          --pending_;
          continue;
        }
      }
      --counts_.live;
      return;
    }
  }
  Serve serve_;
  Create create_;
  const std::chrono::milliseconds keep_;
  Counts counts_;
  std::mutex mutex_;
  std::condition_variable ready_;
  int queue_[capacity]{};
  unsigned head_{}, pending_{};
};
}  // namespace idroid::mac_gpu
