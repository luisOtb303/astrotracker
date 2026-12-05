// Test del decodificador paralelo con entrega en orden.
//
// Es el que usa la exportación de fotos: varias fotos se decodifican a la vez
// (una por hilo), pero el consumidor las recibe en el orden pedido para que el
// vídeo salga igual que decodificando en serie.

#include "stills/ParallelFrameReader.h"

#include <opencv2/core.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            ++g_failures;                                                            \
            std::printf("FALLO en linea %d: %s\n", __LINE__, #cond);                 \
        }                                                                            \
    } while (0)

int main()
{
    const int n = 24;
    std::vector<int64_t> idx(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        idx[static_cast<size_t>(i)] = i;

    // Caso normal: las fotos llegan en orden aunque se decodifiquen en paralelo.
    {
        std::atomic<int> decoded{0};
        ParallelFrameReader reader(
            idx,
            [&decoded](int64_t i, cv::Mat& out) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                out = cv::Mat(8, 8, CV_8UC1, cv::Scalar(static_cast<double>(i)));
                ++decoded;
                return true;
            },
            4, 3);

        bool orderOk = true;
        for (size_t pos = 0; pos < idx.size(); ++pos) {
            cv::Mat f;
            if (!reader.waitFor(pos, f) || f.empty() ||
                f.at<uchar>(0, 0) != static_cast<uchar>(pos))
                orderOk = false;
        }
        CHECK(orderOk);
        CHECK(decoded.load() == n);
    }

    // Una foto ilegible no bloquea a las siguientes.
    {
        ParallelFrameReader reader(
            {0, 1, 2},
            [](int64_t i, cv::Mat& out) {
                if (i == 1)
                    return false;
                out = cv::Mat(4, 4, CV_8UC1, cv::Scalar(1));
                return true;
            },
            2, 2);
        cv::Mat f;
        CHECK(reader.waitFor(0, f) && !f.empty());
        CHECK(!reader.waitFor(1, f));
        CHECK(reader.waitFor(2, f) && !f.empty());
    }

    // requestStop despierta al consumidor que espera una foto que ya no vendrá.
    {
        ParallelFrameReader reader(
            idx,
            [](int64_t, cv::Mat& out) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                out = cv::Mat(4, 4, CV_8UC1, cv::Scalar(0));
                return true;
            },
            2, 2);
        cv::Mat f;
        CHECK(reader.waitFor(0, f));
        reader.requestStop();
        CHECK(!reader.waitFor(idx.size() - 1, f));
    }

    // Posición fuera de rango: no espera ni toca la imagen de salida.
    {
        ParallelFrameReader reader({0}, [](int64_t, cv::Mat& out) {
            out = cv::Mat(4, 4, CV_8UC1, cv::Scalar(1));
            return true;
        }, 1, 1);
        cv::Mat f(2, 2, CV_8UC1, cv::Scalar(7));
        CHECK(!reader.waitFor(5, f));
        CHECK(f.empty());
    }

    if (g_failures == 0) {
        std::printf("test_parallelreader: OK\n");
        return 0;
    }
    std::printf("test_parallelreader: %d fallo(s)\n", g_failures);
    return 1;
}
