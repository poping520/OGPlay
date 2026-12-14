// Fork-join worker pool used by the game thread for skinning, particles and culling.
#pragma once

#include <pthread.h>

#include <atomic>
#include <functional>

namespace bench {

class Jobs {
public:
    void Start(int workers);
    void Stop();
    // Runs fn(begin, end) over [0, count) in chunks of grain; the caller helps and returns when all are done.
    void ParallelFor(int count, int grain, const std::function<void(int, int)>& fn);

private:
    static void* Main(void* self);
    void Drain();

    pthread_t threads_[8];
    int workers_ = 0;
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake_ = PTHREAD_COND_INITIALIZER;
    pthread_cond_t done_ = PTHREAD_COND_INITIALIZER;
    const std::function<void(int, int)>* fn_ = nullptr;
    std::atomic<int> next_{0};
    int count_ = 0, grain_ = 1, generation_ = 0, busy_ = 0;
    bool quit_ = false;
};

}  // namespace bench
