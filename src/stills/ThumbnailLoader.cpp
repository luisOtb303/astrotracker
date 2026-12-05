#include "stills/ThumbnailLoader.h"

#include "stills/PhotoSequenceReader.h"

#include <QMetaType>

#include <algorithm>
#include <thread>
#include <vector>

namespace {
// LibRaw abre un archivo por llamada, así que decodificar miniaturas escala
// bien; más de cuatro hilos no aporta y satura el disco.
constexpr int kMaxThreads = 4;
} // namespace

ThumbnailLoader::ThumbnailLoader(const QStringList& paths, int maxDim, QObject* parent)
    : QThread(parent)
    , paths_(paths)
    , maxDim_(maxDim)
{
    qRegisterMetaType<cv::Mat>("cv::Mat");
}

ThumbnailLoader::~ThumbnailLoader()
{
    shutdown();
}

void ThumbnailLoader::shutdown()
{
    stop_.store(true);
    wait();
}

void ThumbnailLoader::run()
{
    const int n = static_cast<int>(paths_.size());
    if (n <= 0)
        return;

    const unsigned hw = std::thread::hardware_concurrency();
    const int threads = std::clamp(static_cast<int>(hw == 0 ? 1 : hw), 1, kMaxThreads);
    const int count = std::min(threads, n);

    std::atomic<int> next{0};
    const auto worker = [this, n, &next] {
        for (;;) {
            if (stop_.load())
                return;
            const int i = next.fetch_add(1);
            if (i >= n)
                return;
            cv::Mat thumb;
            if (PhotoSequenceReader::thumbnailPath(paths_[i].toStdString(), thumb, maxDim_) &&
                !thumb.empty())
                emit thumbReady(i, thumb);
        }
    };

    if (count == 1) {
        worker();
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        pool.emplace_back(worker);
    for (std::thread& t : pool)
        t.join();
}
