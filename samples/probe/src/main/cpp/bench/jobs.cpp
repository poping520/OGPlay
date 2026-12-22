#include "jobs.h"

namespace bench {

void Jobs::Start(int workers) {
    quit_ = false;
    workers_ = workers > 8 ? 8 : workers;
    for (int i = 0; i < workers_; ++i)
        pthread_create(&threads_[i], nullptr, &Jobs::Main, this);
}

void Jobs::Stop() {
    pthread_mutex_lock(&mutex_);
    quit_ = true;
    pthread_cond_broadcast(&wake_);
    pthread_mutex_unlock(&mutex_);
    for (int i = 0; i < workers_; ++i)
        pthread_join(threads_[i], nullptr);
    workers_ = 0;
}

void Jobs::Drain() {
    for (;;) {
        int begin = next_.fetch_add(grain_);
        if (begin >= count_) return;
        int end = begin + grain_ < count_ ? begin + grain_ : count_;
        (*fn_)(begin, end);
    }
}

void* Jobs::Main(void* raw) {
    Jobs* self = static_cast<Jobs*>(raw);
    int seen = 0;
    pthread_mutex_lock(&self->mutex_);
    for (;;) {
        while (!self->quit_ && self->generation_ == seen)
            pthread_cond_wait(&self->wake_, &self->mutex_);
        if (self->quit_) break;
        seen = self->generation_;
        if (!self->fn_) continue;  // Woke after the range was finished; the next one may be set up at any time.
        ++self->busy_;
        pthread_mutex_unlock(&self->mutex_);
        self->Drain();
        pthread_mutex_lock(&self->mutex_);
        if (--self->busy_ == 0) pthread_cond_signal(&self->done_);
    }
    pthread_mutex_unlock(&self->mutex_);
    return nullptr;
}

void Jobs::ParallelFor(int count, int grain, const std::function<void(int, int)>& fn) {
    if (count <= 0) return;
    if (workers_ == 0 || count <= grain) {
        fn(0, count);
        return;
    }
    pthread_mutex_lock(&mutex_);
    fn_ = &fn;
    count_ = count;
    grain_ = grain;
    next_.store(0);
    ++generation_;
    pthread_cond_broadcast(&wake_);
    pthread_mutex_unlock(&mutex_);
    Drain();
    pthread_mutex_lock(&mutex_);
    // Workers that woke for this generation hold busy_; one that has not woken yet will find fn_ cleared
    // and go back to sleep, so waiting for busy_ to drop to zero after the range is exhausted is enough.
    while (busy_ > 0)
        pthread_cond_wait(&done_, &mutex_);
    fn_ = nullptr;
    pthread_mutex_unlock(&mutex_);
}

}  // namespace bench
