#pragma once

#include <QStringList>
#include <QThread>
#include <atomic>
#include <cstdint>
#include <opencv2/core.hpp>

// Genera las miniaturas del filmstrip fuera del hilo de UI.
//
// Abrir una carpeta grande decodificaba una miniatura por foto de forma
// síncrona antes de poder usar la ventana. Aquí se reparte el trabajo entre
// unos pocos hilos y cada miniatura llega por `thumbReady` en cuanto está
// lista, así que el panel responde desde el primer momento. El resultado de
// cada foto es idéntico al de decodificarla en serie.
class ThumbnailLoader : public QThread
{
    Q_OBJECT

public:
    ThumbnailLoader(const QStringList& paths, int maxDim, QObject* parent = nullptr);
    ~ThumbnailLoader() override;

    void shutdown();

signals:
    // `index` es la posición de la foto dentro de `paths`.
    void thumbReady(int64_t index, const cv::Mat& thumb);

protected:
    void run() override;

private:
    QStringList paths_;
    int maxDim_ = 0;
    std::atomic<bool> stop_{false};
};
