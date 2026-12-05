#include "stills/PhotoExportWorker.h"

#include "common/AppLog.h"
#include "common/ImageAdjust.h"
#include "processing/BorderHandler.h"
#include "stills/ParallelFrameReader.h"
#include "video/FFmpegVideoWriter.h"

#include <QDir>
#include <QSize>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <numeric>
#include <vector>

namespace {

QSize canvasOf(PhotoExportWorker::Resolution r)
{
    switch (r) {
    case PhotoExportWorker::Resolution::HD:
        return QSize(1280, 720);
    case PhotoExportWorker::Resolution::FHD:
        return QSize(1920, 1080);
    case PhotoExportWorker::Resolution::QHD:
        return QSize(2560, 1440);
    case PhotoExportWorker::Resolution::UHD:
        return QSize(3840, 2160);
    default:
        return QSize();
    }
}

// Escala `src` para que quepa en el lienzo y rellena con negro hasta el tamaño
// exacto del lienzo (mantiene la relación de aspecto). Los vídeos exigen un
// tamaño fijo para todos los frames.
//
// No copia si ya tiene el tamaño del lienzo (devolver un clon era un frame
// entero de más por foto) y usa interpolación lineal al ampliar: INTER_AREA
// está pensado para reducir, no para ampliar.
cv::Mat fitToCanvas(const cv::Mat& src, const QSize& canvas)
{
    if (src.empty() || canvas.isEmpty())
        return src;
    if (src.cols == canvas.width() && src.rows == canvas.height())
        return src;
    const double s = std::min(static_cast<double>(canvas.width()) / src.cols,
                              static_cast<double>(canvas.height()) / src.rows);
    cv::Mat scaled;
    cv::resize(src, scaled, cv::Size(), s, s,
               s > 1.0 ? cv::INTER_LINEAR : cv::INTER_AREA);
    cv::Mat out(canvas.height(), canvas.width(), src.type(), cv::Scalar::all(0));
    scaled.copyTo(out(cv::Rect((out.cols - scaled.cols) / 2,
                               (out.rows - scaled.rows) / 2,
                               scaled.cols, scaled.rows)));
    return out;
}

// Brillo medio de la zona central (donde está el disco al centrar). Se usa
// como referencia para normalizar el brillo y evitar el parpadeo entre fotos.
// Se mide sobre una versión reducida: en Original el frame completo son decenas
// de megapíxeles y la media no cambia por escalarlo.
double centralMean(const cv::Mat& bgr)
{
    cv::Mat small = bgr;
    const int longest = std::max(bgr.cols, bgr.rows);
    if (longest > 512) {
        const double s = 512.0 / longest;
        cv::resize(bgr, small, cv::Size(), s, s, cv::INTER_AREA);
    }
    cv::Mat g;
    cv::cvtColor(small, g, cv::COLOR_BGR2GRAY);
    const int x0 = g.cols * 3 / 10;
    const int y0 = g.rows * 3 / 10;
    const int w = std::max(1, g.cols * 4 / 10);
    const int h = std::max(1, g.rows * 4 / 10);
    return cv::mean(g(cv::Rect(x0, y0, w, h)))[0];
}

// Ganancia máxima de la normalización de brillo: una foto mucho más oscura
// que la primera (p. ej. totalidad del eclipse) no se debe "recuperar" a
// base de saturarla; se limita el ajuste.
constexpr double kNormMaxGain = 3.0;

} // namespace

void PhotoExportWorker::run()
{
    std::vector<std::string> paths;
    paths.reserve(static_cast<size_t>(paths_.size()));
    for (const QString& p : paths_)
        paths.push_back(p.toStdString());

    PhotoSequenceReader reader;
    if (!reader.open(paths)) {
        emit finished(false, QStringLiteral("No se pudo abrir la secuencia"), 0);
        return;
    }
    const int64_t n = reader.count();
    if (n <= 0) {
        emit finished(false, QStringLiteral("Secuencia vacía"), 0);
        return;
    }

    const bool toVideo = settings_.format == Format::Mp4;
    const QString stem = settings_.baseName.isEmpty() ? QStringLiteral("centrada")
                                                     : settings_.baseName;
    const QString outDesc = toVideo ? settings_.outFile
                                    : QDir(settings_.outDir).filePath(
                                          QStringLiteral("%1_0000.%2")
                                              .arg(stem)
                                              .arg(settings_.format == Format::Png ? QStringLiteral("png")
                                                                                   : QStringLiteral("jpg")));
    AppLog::info(QStringLiteral("Exportando %1 fotos como %2 → %3")
                     .arg(n)
                     .arg(toVideo ? QStringLiteral("MP4") : QStringLiteral("imágenes"))
                     .arg(outDesc));

    QSize canvas = canvasOf(settings_.resolution);
    if (toVideo && canvas.isEmpty()) {
        // Vídeo a tamaño nativo: las dimensiones ya vienen de la cabecera del
        // primer archivo, no hace falta decodificar una foto solo para medirla.
        if (reader.width() > 0 && reader.height() > 0) {
            canvas = QSize(reader.width(), reader.height());
        } else {
            cv::Mat f0;
            if (settings_.resolution == Resolution::Original)
                reader.readFullRes8(0, f0);
            else
                reader.readAt(0, f0, analysisDim_);
            canvas = QSize(f0.cols, f0.rows);
        }
    }

    std::unique_ptr<FFmpegVideoWriter> writer;
    if (toVideo) {
        writer = std::make_unique<FFmpegVideoWriter>();
        if (!writer->open(settings_.outFile.toStdString(), canvas.width(), canvas.height(),
                          settings_.fps)) {
            emit finished(false, QStringLiteral("No se pudo crear el vídeo MP4"), 0);
            return;
        }
    } else {
        QDir().mkpath(settings_.outDir);
    }

    const BorderMode mode = settings_.borderMode == 1 ? BorderMode::Replicate : BorderMode::Black;
    const int interp = toVideo ? std::max(0, settings_.interp) : 0;
    const bool normBright = toVideo && settings_.normalizeBrightness;

    // Solo se decodifican las fotos seleccionadas: antes se leía cada foto y se
    // descartaba después, pagando el decodificado igual.
    std::vector<int64_t> indices;
    indices.reserve(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i) {
        const bool selected =
            selection_.empty() || (i < static_cast<int64_t>(selection_.size()) &&
                                   selection_[static_cast<size_t>(i)]);
        if (selected)
            indices.push_back(i);
    }
    const int total = static_cast<int>(indices.size());
    if (total == 0) {
        emit finished(false, QStringLiteral("No hay fotos seleccionadas"), 0);
        return;
    }

    const bool original = settings_.resolution == Resolution::Original;
    const int threads = ParallelFrameReader::recommendedThreads(reader.width(),
                                                               reader.height());
    ParallelFrameReader frames(
        indices,
        [&reader, original, this](int64_t idx, cv::Mat& out) {
            return original ? reader.readFullRes8(idx, out)
                            : reader.readAt(idx, out, analysisDim_);
        },
        threads, threads + 1);

    double refMean = 0.0;
    bool haveRef = false;
    cv::Mat prevCanvas;
    bool havePrev = false;
    int done = 0;
    int written = 0;

    for (size_t pos = 0; pos < indices.size(); ++pos) {
        if (stop_.load()) {
            frames.requestStop();
            break;
        }

        const int64_t i = indices[pos];
        emit photoProcessed(i);

        cv::Mat work;
        if (!frames.waitFor(pos, work)) {
            if (!stop_.load()) {
                AppLog::warn(QStringLiteral("no se pudo leer la foto %1")
                                 .arg(QString::fromStdString(reader.fileName(i))));
            }
            continue;
        }

        const bool hasTrack = i < static_cast<int64_t>(tracks_.size()) &&
                              tracks_[static_cast<size_t>(i)].radius > 0.f;
        if (pos % 10 == 0 || total <= 10) {
            AppLog::info(QStringLiteral("procesando %1 (%2/%3) → %4")
                             .arg(QString::fromStdString(reader.fileName(i)))
                             .arg(done + 1)
                             .arg(total)
                             .arg(hasTrack ? QStringLiteral("centrando")
                                           : QStringLiteral("directo")));
        }

        double scale = 1.0;
        if (original) {
            const double nativeMax = std::max(work.cols, work.rows);
            scale = (analysisDim_ > 0 && nativeMax > 0) ? nativeMax / analysisDim_ : 1.0;
        }

        // Ajuste de imagen antes del centrado/normalización.
        // Usar override por foto si existe, sino ajuste global.
        ImageAdjust adj = settings_.adjust;
        const auto it = settings_.photoAdjusts.find(static_cast<int>(i));
        if (it != settings_.photoAdjusts.end())
            adj = it->second;
        // Un ajuste neutro devolvía un clon del frame completo: si no hay nada
        // que aplicar, se sigue con la imagen ya decodificada.
        if (!adj.isDefault() || !settings_.hotMask.empty())
            work = img::apply(work, adj, settings_.hotMask);

        // Centrado igual que el visor; las fotos sin resultado válido se
        // exportan sin desplazar (regla: nunca descartar frames).
        cv::Mat out;
        if (hasTrack) {
            const cv::Point2f center = tracks_[static_cast<size_t>(i)].center *
                                       static_cast<float>(scale);
            const cv::Point2f offset(work.cols / 2.0f - center.x,
                                     work.rows / 2.0f - center.y);
            out = BorderHandler::apply(work, offset, mode);
        } else {
            // Sin desplazamiento no hace falta copiar: `out` comparte los datos
            // de `work` (que sigue vivo por el contador de referencias).
            out = work;
        }

        // Ajustar al lienzo antes del fundido: los intermedios se calculan al
        // tamaño final (en Original el fundido a resolución nativa era una
        // operación de decenas de megapíxeles por cada fotograma extra).
        cv::Mat frame = fitToCanvas(out, canvas);

        // Normalización de brillo: todas las fotos al brillo medio de la
        // primera, para que la transición no "parpadee". Con tope de ganancia:
        // una foto mucho más oscura (totalidad) se ajusta como máximo ×3 y
        // nunca hasta saturarla.
        if (normBright) {
            const double m = centralMean(frame);
            if (!haveRef) {
                refMean = m;
                haveRef = true;
            } else if (refMean > 5.0 && m > 1.0) {
                const double k = refMean / m;
                const double capped = std::clamp(k, 1.0 / kNormMaxGain, kNormMaxGain);
                if (std::abs(capped - 1.0) > 0.02) {
                    if (capped != k)
                        AppLog::warn(QStringLiteral(
                                         "brillo muy distinto en %1: ganancia limitada "
                                         "de ×%2 a ×%3")
                                         .arg(QString::fromStdString(reader.fileName(i)))
                                         .arg(k, 0, 'f', 2)
                                         .arg(capped, 0, 'f', 2));
                    // In-place: evita una imagen float del tamaño del lienzo.
                    frame.convertTo(frame, -1, capped);
                }
            }
        }

        if (toVideo) {
            // Transiciones suavizadas: fotogramas intermedios entre esta foto y
            // la anterior, como fundido cruzado de los dos frames ya centrados
            // (el disco queda en el centro en todo momento; solo el fondo se
            // desliza).
            if (havePrev && interp > 0) {
                for (int j = 1; j <= interp; ++j) {
                    const double t = static_cast<double>(j) / (interp + 1);
                    const double u = t * t * (3.0 - 2.0 * t); // smoothstep
                    cv::Mat f;
                    cv::addWeighted(prevCanvas, 1.0 - u, frame, u, 0.0, f);
                    if (writer->write(f))
                        ++written;
                }
            }
            if (writer->write(frame))
                ++written;
            prevCanvas = frame;
            havePrev = true;
            if (pos % 10 == 9 || pos + 1 == indices.size()) {
                AppLog::info(QStringLiteral("  %1/%2 fotos → %3 frames")
                                 .arg(pos + 1)
                                 .arg(static_cast<int>(indices.size()))
                                 .arg(written));
            }
        } else {
            const QString name = QStringLiteral("%1_%2.%3")
                                     .arg(stem)
                                     .arg(static_cast<long long>(i), 4, 10, QLatin1Char('0'))
                                     .arg(settings_.format == Format::Png ? QStringLiteral("png")
                                                                          : QStringLiteral("jpg"));
            const QString path = QDir(settings_.outDir).filePath(name);
            const std::vector<int> params = settings_.format == Format::Png
                                                ? std::vector<int>{}
                                                : std::vector<int>{cv::IMWRITE_JPEG_QUALITY, 95};
            if (cv::imwrite(path.toStdString(), frame, params))
                ++written;
        }

        ++done;
        emit progress(done, total);
    }

    if (toVideo) {
        writer->close();
        written = writer->frameCount();
    }

    const bool stopped = stop_.load();
    if (written > 0)
        AppLog::info(QStringLiteral("Exportación finalizada: %1 frames de %2 fotos")
                         .arg(written)
                         .arg(done));
    emit finished(!stopped, stopped ? QStringLiteral("Exportación detenida") : QString(),
                  written);
}
