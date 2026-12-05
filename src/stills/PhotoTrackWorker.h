#pragma once

#include "common/AppLog.h"
#include "common/CircleF.h"
#include "stills/ParallelFrameReader.h"
#include "stills/PhotoSequenceReader.h"
#include "tracking/DiscArcFit.h"
#include "tracking/DiscTracker.h"

#include <QStringList>
#include <QThread>
#include <QVector>
#include <algorithm>
#include <atomic>
#include <map>
#include <numeric>
#include <opencv2/imgproc.hpp>
#include <vector>

// Worker en hilo separado que sigue el disco foto a foto sobre una secuencia
// abierta localmente (no comparte el lector de la UI). Dos modos:
//
// 1. Foto a foto (photoByPhoto_=true, por defecto): ejecuta DiscArcFit en cada
//    foto de forma independiente. Si la detección falla, usa la foto anterior
//    como fallback. No necesita semilla (se auto-detecta).
//
// 2. Tracking secuencial (photoByPhoto_=false): usa DiscTracker con semilla,
//    pasada forward y backward. Modo legacy.
//
// El resultado por foto se empaqueta como QVector<double> con zancada 7:
// (cx, cy, radio, status, predicted, confianza, método).
class PhotoTrackWorker : public QThread
{
    Q_OBJECT

public:
    PhotoTrackWorker(const QStringList& paths, const CircleF& seed, int64_t seedIndex,
                     int analysisDim, const DiscTrackerParams& params,
                     const TrackingProfile& profile,
                     const std::map<int64_t, DiscMethod>& methodOverrides,
                     const std::vector<bool>& locked = {},
                     QObject* parent = nullptr,
                     bool photoByPhoto = true)
        : QThread(parent)
        , paths_(paths)
        , seed_(seed)
        , seedIndex_(seedIndex)
        , analysisDim_(analysisDim)
        , params_(params)
        , profile_(profile)
        , overrides_(methodOverrides)
        , locked_(locked)
        , photoByPhoto_(photoByPhoto)
    {
    }

    void requestStop() { stop_.store(true); }

    void run() override
    {
        std::vector<std::string> paths;
        paths.reserve(static_cast<size_t>(paths_.size()));
        for (const QString& p : paths_)
            paths.push_back(p.toStdString());

        PhotoSequenceReader reader;
        if (!reader.open(paths)) {
            emit finished(false, QStringLiteral("No se pudo abrir la secuencia"), QVector<double>());
            return;
        }

        const int64_t n = reader.count();
        if (n <= 0) {
            emit finished(false, QStringLiteral("Secuencia vacía"), QVector<double>());
            return;
        }

        QVector<double> res;
        res.fill(0.0, static_cast<int>(n) * 7);

        if (photoByPhoto_)
            runPhotoByPhoto(reader, res, n);
        else
            runSequential(reader, res, n);

        emit finished(!stop_.load(), QString(), res);
    }

signals:
    void progress(int done, int total);
    void finished(bool ok, const QString& error, const QVector<double>& results);
    void reacquired(int64_t index, int predictedBefore);
    void photoProcessed(int64_t index);

private:
    // ── Modo foto a foto: DiscArcFit independiente por foto ──────────────

    void runPhotoByPhoto(PhotoSequenceReader& reader, QVector<double>& res, int64_t n)
    {
        // Decodificar por delante en varios hilos y seguir en orden: cada foto
        // se procesa exactamente igual que antes, pero el demosaico de las
        // siguientes ya está hecho cuando le toca el turno a su detección.
        std::vector<int64_t> order(static_cast<size_t>(n));
        std::iota(order.begin(), order.end(), int64_t{0});
        const int threads =
            ParallelFrameReader::recommendedThreads(reader.width(), reader.height());
        ParallelFrameReader frames(
            std::move(order),
            [&reader, this](int64_t idx, cv::Mat& out) {
                return reader.readAt(idx, out, analysisDim_);
            },
            threads, threads + 1);

        cv::Point2f prevCenter = seed_.center;
        float prevRadius = seed_.radius;
        // hasPrev: tenemos una posici?n de referencia (semilla o detecci?n).
        // hasConfirmedPrev: la referencia viene de una detecci?n real, no solo
        // de la semilla (importa cuando la semilla est? lejos del frame actual).
        bool hasPrev = (seed_.radius > 0.f);
        bool hasConfirmedPrev = false;

        for (int64_t i = 0; i < n && !stop_.load(); ++i) {
            emit photoProcessed(i);
            cv::Mat frame;
            const bool ok = frames.waitFor(static_cast<size_t>(i), frame);
            if (!ok && stop_.load())
                break;
            trackOnePhotoByPhoto(i, frame, ok, reader, res, prevCenter, prevRadius,
                                 hasPrev, hasConfirmedPrev);
            emit progress(static_cast<int>(i + 1), static_cast<int>(n));
        }
        if (stop_.load())
            frames.requestStop();
    }

    void trackOnePhotoByPhoto(int64_t i, const cv::Mat& frame, bool frameOk,
                              PhotoSequenceReader& reader, QVector<double>& res,
                              cv::Point2f& prevCenter, float& prevRadius, bool& hasPrev,
                              bool& hasConfirmedPrev)
    {
        const bool locked = locked_.size() > static_cast<size_t>(i) && locked_[i];

        if (!frameOk || frame.empty()) {
            if (!locked) {
                AppLog::warn(QStringLiteral("no se pudo leer la foto %1 - %2")
                                 .arg(i + 1)
                                 .arg(QString::fromStdString(reader.fileName(i))));
                const int k = static_cast<int>(i) * 7;
                res[k + 3] = static_cast<double>(static_cast<int>(TrackStatus::LOST));
                res[k + 4] = 1.0;
            }
            return;
        }

        cv::Mat gray;
        cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
        cv::GaussianBlur(gray, gray, cv::Size(0, 0), 1.2);

        const cv::Rect full(0, 0, gray.cols, gray.rows);
        const bool fixedRadius = (seed_.radius > 0.f);
        const float radius = fixedRadius ? seed_.radius
                                         : (hasPrev ? prevRadius
                                                    : std::max(20.f, 0.10f * static_cast<float>(gray.cols)));
        const cv::Point2f prior = hasPrev
            ? prevCenter
            : (fixedRadius ? seed_.center
                           : cv::Point2f(gray.cols * 0.5f, gray.rows * 0.5f));

        // Cuando el radio es conocido (semilla de eclipse/Sol-Luna), se ajusta
        // un c?rculo de radio FIJO: el centro del disco solar sigue siendo el
        // mismo aunque la Luna lo tape. No se deja derivar el radio (eso hac?a
        // que el ajuste se "pegara" al blob de la luna/cresciente). Sin radio
        // conocido se usa el barrido de radio como semilla.
        DiscArcEstimate e;
        if (fixedRadius) {
            e = DiscArcFit::fitFixedRadius(gray, full, prior, radius, 3.f);
        } else {
            e = DiscArcFit::fitDisc(gray, full, prior, radius, 3.f);
        }

        // Gate de saturaci?n: un blob sobreexpuesto (p?xeles a 255) deforma el
        // contorno; el ajuste de c?rculo sobre ese contorno no es fiable (el
        // borde real del limbo se perdi?). En ese caso se cae a predicci?n.
        bool saturated = false;
        if (fixedRadius && e.ok) {
            const int rWin = std::max(8, cvRound(radius * 1.6f));
            cv::Rect win(cvRound(prior.x) - rWin, cvRound(prior.y) - rWin,
                         2 * rWin, 2 * rWin);
            win &= full;
            if (win.width > 8 && win.height > 8) {
                cv::Mat roi = gray(win);
                const int sat = cv::countNonZero(roi >= 250);
                const float discArea = static_cast<float>(CV_PI) * radius * radius;
                // Mucha saturaci?n respecto al ?rea del disco => contorno quemado.
                saturated = discArea > 0.f && sat > 0.35f * discArea;
            }
        }

        // Si la referencia es solo la semilla (no una detecci?n confirmada),
        // no limitar por salto: la foto puede estar lejos de la semilla.
        const float maxJump = fixedRadius ? std::max(80.f, radius * 1.5f)
                                          : std::max(120.f, radius * 2.0f);
        const bool jumpOk = (!hasConfirmedPrev && fixedRadius)
                                ? true
                                : (e.ok && (cv::norm(e.center - prior) <= maxJump));
        const bool centerOk = e.ok && jumpOk;
        const bool goodFit = e.ok && centerOk && !saturated &&
                             e.support >= 12 && e.spanDeg >= 35.f;

        DiscTrack t;
        if (goodFit) {
            t.center = e.center;
            t.radius = fixedRadius ? seed_.radius : e.radius;
            t.status = TrackStatus::VALID;
            t.predicted = false;
            t.confidence = std::min(1.0f, static_cast<float>(e.support) / 50.0f);
            t.method = fixedRadius ? DiscMethod::KnownRadius : DiscMethod::ArcBlob;

            // Radio conocido: nunca actualizar el radio desde la detecci?n.
            // Sin radio conocido, solo aceptar el radio nuevo si es plausible.
            if (!fixedRadius) {
                if (hasPrev && std::abs(e.radius - prevRadius) > 5.0f)
                    t.status = TrackStatus::UNCERTAIN;
                // Solo consolidar el prior cuando la detecci?n es fiable.
                prevCenter = e.center;
                prevRadius = e.radius;
                hasPrev = true;
                hasConfirmedPrev = true;
            } else {
                // Detecci?n fiable con radio fijo: actualizar solo el centro.
                prevCenter = e.center;
                hasPrev = true;
                hasConfirmedPrev = true;
            }
        } else if (hasPrev || fixedRadius) {
            // Detecci?n mala (arco insuficiente, salto, o saturaci?n): mantener
            // la predicci?n/?ltimo centro conocido. NO envenenar el prior.
            const cv::Point2f keepCenter = hasPrev ? prevCenter : seed_.center;
            const float keepRadius = fixedRadius ? seed_.radius : prevRadius;
            t.center = keepCenter;
            t.radius = keepRadius;
            t.status = TrackStatus::UNCERTAIN;
            t.predicted = true;
            t.confidence = 0.0f;
            t.method = DiscMethod::Prediction;
            // prevCenter/prevRadius NO se actualizan con una detecci?n mala.
            if (!hasPrev && fixedRadius) {
                prevCenter = seed_.center;
                prevRadius = seed_.radius;
                hasPrev = true;
            }
        } else {
            t.center = cv::Point2f(0, 0);
            t.radius = 0;
            t.status = TrackStatus::LOST;
            t.predicted = true;
            t.confidence = 0.0f;
            t.method = DiscMethod::Prediction;
        }

        const QString state = t.predicted
            ? QStringLiteral("supuesta")
            : (t.status == TrackStatus::VALID
                ? QStringLiteral("v?lida")
                : QStringLiteral("dudosa"));
        AppLog::info(
            QStringLiteral("foto %1/%2 - %3 -> %4 (%5,%6,r%7) - %8 %9%%10")
                .arg(i + 1)
                .arg(reader.count())
                .arg(QString::fromStdString(reader.fileName(i)))
                .arg(state)
                .arg(t.center.x, 0, 'f', 0)
                .arg(t.center.y, 0, 'f', 0)
                .arg(t.radius, 0, 'f', 0)
                .arg(QString::fromUtf8(methodName(t.method)))
                .arg(std::lround(t.confidence * 100.0f))
                .arg(saturated ? QStringLiteral(" [saturada]") : QString()));

        if (locked)
            return;

        const int k = static_cast<int>(i) * 7;
        res[k] = t.center.x;
        res[k + 1] = t.center.y;
        res[k + 2] = t.radius;
        res[k + 3] = static_cast<double>(static_cast<int>(t.status));
        res[k + 4] = t.predicted ? 1.0 : 0.0;
        res[k + 5] = t.confidence;
        res[k + 6] = static_cast<double>(static_cast<int>(t.method));
    }

    // ── Modo secuencial legacy: DiscTracker con semilla ──────────────────

    void runSequential(PhotoSequenceReader& reader, QVector<double>& res, int64_t n)
    {
        const int64_t start = std::min(std::max<int64_t>(seedIndex_, 0), n - 1);

        const auto methodFor = [this](int64_t i) {
            const auto it = overrides_.find(i);
            return it != overrides_.end() ? it->second : DiscMethod::Prediction;
        };

        const auto trackOne = [&](int64_t i, const cv::Mat& frame, bool frameOk,
                                  DiscTracker& tracker) {
            const bool locked = locked_.size() > static_cast<size_t>(i) && locked_[i];
            if (frameOk && !frame.empty()) {
                tracker.setSingleMethod(methodFor(i));
                const DiscTrack t = tracker.track(frame);
                const QString state = t.predicted
                    ? QStringLiteral("supuesta")
                    : (t.status == TrackStatus::VALID
                        ? QStringLiteral("válida")
                        : QStringLiteral("dudosa"));
                AppLog::info(
                    QStringLiteral("foto %1/%2 · %3 → %4 (%5,%6,r%7) · %8 %9%")
                        .arg(i + 1)
                        .arg(n)
                        .arg(QString::fromStdString(reader.fileName(i)))
                        .arg(state)
                        .arg(t.center.x, 0, 'f', 0)
                        .arg(t.center.y, 0, 'f', 0)
                        .arg(t.radius, 0, 'f', 0)
                        .arg(QString::fromUtf8(methodName(t.method)))
                        .arg(std::lround(t.confidence * 100.0f)));
                if (t.reacquired) {
                    emit reacquired(i, t.predictedBefore);
                    AppLog::warn(
                        QStringLiteral("re-adquirido en la foto %1 tras %2 supuestas")
                            .arg(i + 1)
                            .arg(t.predictedBefore));
                }
                if (locked)
                    return;
                const int k = static_cast<int>(i) * 7;
                res[k] = t.center.x;
                res[k + 1] = t.center.y;
                res[k + 2] = t.radius;
                res[k + 3] = static_cast<double>(static_cast<int>(t.status));
                res[k + 4] = t.predicted ? 1.0 : 0.0;
                res[k + 5] = t.confidence;
                res[k + 6] = static_cast<double>(static_cast<int>(t.method));
            } else {
                if (locked)
                    return;
                AppLog::warn(QStringLiteral("no se pudo leer la foto %1 · %2")
                                 .arg(i + 1)
                                 .arg(QString::fromStdString(reader.fileName(i))));
                const int k = static_cast<int>(i) * 7;
                res[k + 3] = static_cast<double>(static_cast<int>(TrackStatus::LOST));
                res[k + 4] = 1.0;
            }
        };

        const int threads =
            ParallelFrameReader::recommendedThreads(reader.width(), reader.height());
        const auto readFrame = [&reader, this](int64_t idx, cv::Mat& out) {
            return reader.readAt(idx, out, analysisDim_);
        };

        // Hacia delante: decodificado en paralelo, seguimiento en orden.
        {
            std::vector<int64_t> order;
            order.reserve(static_cast<size_t>(n - start));
            for (int64_t i = start; i < n; ++i)
                order.push_back(i);
            ParallelFrameReader frames(order, readFrame, threads, threads + 1);

            DiscTracker forward(params_);
            forward.setProfile(profile_);
            forward.init(seed_.center, seed_.radius);
            for (size_t k = 0; k < order.size() && !stop_.load(); ++k) {
                const int64_t i = order[k];
                emit photoProcessed(i);
                cv::Mat frame;
                const bool ok = frames.waitFor(k, frame);
                if (!ok && stop_.load())
                    break;
                trackOne(i, frame, ok, forward);
                emit progress(static_cast<int>(i - start + 1), static_cast<int>(n));
            }
            if (stop_.load())
                frames.requestStop();
        }

        // Hacia atrás desde la semilla. El orden de consumo es descendente, así
        // que el lector se construye con esa misma lista.
        {
            std::vector<int64_t> order;
            order.reserve(static_cast<size_t>(start));
            for (int64_t i = start - 1; i >= 0; --i)
                order.push_back(i);
            ParallelFrameReader frames(order, readFrame, threads, threads + 1);

            DiscTracker backward(params_);
            backward.setProfile(profile_);
            backward.init(seed_.center, seed_.radius);
            for (size_t k = 0; k < order.size() && !stop_.load(); ++k) {
                const int64_t i = order[k];
                emit photoProcessed(i);
                cv::Mat frame;
                const bool ok = frames.waitFor(k, frame);
                if (!ok && stop_.load())
                    break;
                trackOne(i, frame, ok, backward);
                emit progress(static_cast<int>(start - i + (n - start)), static_cast<int>(n));
            }
            if (stop_.load())
                frames.requestStop();
        }
    }

    // ── Miembros ─────────────────────────────────────────────────────────

    QStringList paths_;
    CircleF seed_;
    int64_t seedIndex_ = 0;
    int analysisDim_ = 0;
    DiscTrackerParams params_;
    TrackingProfile profile_;
    std::map<int64_t, DiscMethod> overrides_;
    std::vector<bool> locked_;
    bool photoByPhoto_ = true;
    std::atomic<bool> stop_{false};
};
