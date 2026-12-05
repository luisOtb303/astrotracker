#include "stills/ParallelFrameReader.h"

#include <algorithm>
#include <thread>
#include <utility>

int ParallelFrameReader::recommendedThreads(int width, int height)
{
    const unsigned hw = std::thread::hardware_concurrency();
    int cpu = hw > 1 ? static_cast<int>(hw) - 1 : 1;
    cpu = std::clamp(cpu, 1, 6);
    const long long pixels = static_cast<long long>(std::max(0, width)) *
                             static_cast<long long>(std::max(0, height));
    if (pixels <= 0)
        return cpu;
    const long long estimated = pixels * 10; // bytes de trabajo por demosaico
    const long long budget = 2LL << 30;      // ~2 GB para decodificados en vuelo
    const int byMemory = static_cast<int>(budget / estimated);
    return std::max(1, std::min(cpu, std::max(1, byMemory)));
}

ParallelFrameReader::ParallelFrameReader(std::vector<int64_t> indices, ReadFn readFn,
                                         int threads, int maxInFlight)
    : indices_(std::move(indices))
    , readFn_(std::move(readFn))
    , maxInFlight_(std::max(1, maxInFlight))
    , slots_(indices_.size())
{
    if (indices_.empty() || !readFn_)
        return;

    const int n = std::max(1, static_cast<int>(indices_.size()));
    threads = std::clamp(threads, 1, n);
    threads_.reserve(static_cast<size_t>(threads));
    for (int i = 0; i < threads; ++i)
        threads_.emplace_back([this] { workerLoop(); });
}

ParallelFrameReader::~ParallelFrameReader()
{
    requestStop();
    for (std::thread& t : threads_) {
        if (t.joinable())
            t.join();
    }
}

void ParallelFrameReader::requestStop()
{
    stop_.store(true);
    freeCv_.notify_all();
    readyCv_.notify_all();
}

bool ParallelFrameReader::waitFor(size_t pos, cv::Mat& out)
{
    out.release();
    if (pos >= indices_.size())
        return false;

    std::unique_lock<std::mutex> lock(mutex_);
    readyCv_.wait(lock, [&] { return slots_[pos].ready || stop_.load(); });
    if (!slots_[pos].ready)
        return false;

    out = std::move(slots_[pos].image);
    const bool ok = slots_[pos].ok;
    slots_[pos].ready = false;
    if (pos + 1 > consumed_)
        consumed_ = pos + 1;
    lock.unlock();
    freeCv_.notify_all();
    return ok;
}

void ParallelFrameReader::workerLoop()
{
    for (;;) {
        size_t pos = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // No adelantar más de maxInFlight imágenes a la posición que el
            // consumidor ya ha recogido: en Original cada imagen son cientos de
            // MB y una ventana sin límite agotaría la memoria.
            freeCv_.wait(lock, [&] {
                return stop_.load() ||
                       (next_.load() < indices_.size() &&
                        next_.load() < consumed_ + static_cast<size_t>(maxInFlight_));
            });
            if (stop_.load())
                return;
            pos = next_.fetch_add(1);
            if (pos >= indices_.size())
                return;
        }

        cv::Mat image;
        bool ok = false;
        try {
            ok = readFn_(indices_[pos], image) && !image.empty();
        } catch (...) {
            ok = false;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            slots_[pos].image = std::move(image);
            slots_[pos].ok = ok;
            slots_[pos].ready = true;
        }
        readyCv_.notify_all();
    }
}
