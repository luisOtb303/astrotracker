#pragma once

#include <opencv2/core.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Decodifica fotos en varios hilos y las entrega en el orden pedido.
//
// El decodificado RAW (LibRaw) trabaja sobre una foto por instancia y es de un
// solo hilo, así que en una secuencia larga domina todo el tiempo de una
// exportación. Repartirlo entre núcleos no cambia el resultado de ninguna foto
// (cada una se procesa exactamente igual que en serie) y es la mejora de
// rendimiento más grande que admite el pipeline actual.
//
// El consumidor pide las posiciones en orden con waitFor(); por delante hay
// como mucho `maxInFlight` imágenes decodificadas, lo que acota la memoria
// (importante en "Original", donde una foto puede ocupar cientos de MB).
class ParallelFrameReader
{
public:
    // `indices` son las fotos a decodificar, en el orden en que se consumirán.
    // `readFn` debe ser seguro entre hilos (PhotoSequenceReader lo es: cada
    // decodificado abre su propio LibRaw y la caché en disco está protegida).
    using ReadFn = std::function<bool(int64_t, cv::Mat&)>;

    ParallelFrameReader(std::vector<int64_t> indices, ReadFn readFn, int threads,
                        int maxInFlight);
    ~ParallelFrameReader();

    ParallelFrameReader(const ParallelFrameReader&) = delete;
    ParallelFrameReader& operator=(const ParallelFrameReader&) = delete;

    // Número de hilos recomendado para decodificar RAW: limitado por CPU y por
    // un presupuesto aproximado de RAM por demosaico (LibRaw trabaja una foto
    // por instancia y a resolución nativa ocupa cientos de MB). Como ventana
    // inicial de imágenes en vuelo se usa `recommendedThreads() + 1`.
    static int recommendedThreads(int width, int height);

    size_t size() const { return indices_.size(); }

    // Espera a que la foto de la posición `pos` esté decodificada y la mueve a
    // `out`. Devuelve false si se pidió parar o si esa foto no se pudo leer.
    bool waitFor(size_t pos, cv::Mat& out);

    void requestStop();

private:
    struct Slot
    {
        bool ready = false;
        bool ok = false;
        cv::Mat image;
    };

    void workerLoop();

    std::vector<int64_t> indices_;
    ReadFn readFn_;
    int maxInFlight_ = 1;
    std::vector<Slot> slots_;
    std::atomic<size_t> next_{0};
    size_t consumed_ = 0; // protegido por mutex_
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::condition_variable freeCv_;  // un productor espera un hueco libre
    std::condition_variable readyCv_; // el consumidor espera una foto lista
    std::vector<std::thread> threads_;
};
