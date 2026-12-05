#pragma once

#include "tiktok-native/live_client.hpp"
#include <QElapsedTimer>
#include <QTimer>
#include <atomic>
#include <future>
#include <vector>

struct obs_output;

class TikTokTnsReporter final : public QObject {
public:
    TikTokTnsReporter(TikTokStudioLive live, std::vector<obs_output*> outputs, QString topicId = {}, QString gameId = {}, QString gameName = {});
    ~TikTokTnsReporter() override;

    void Start();
    void Stop();
    void Wait();

private:
    void Tick();
    void AppendObservation();

    struct Setup { TikTokTnsIntervals intervals; QJsonArray gamePrograms; };
    TikTokStudioLive live_;
    QString topicId_, gameId_, gameName_;
    QJsonArray gamePrograms_;
    std::vector<obs_output*> outputs_;
    QTimer timer_;
    QElapsedTimer batchAge_;
    TikTokTnsIntervals intervals_;
    std::future<Setup> settings_;
    std::future<void> request_;
    std::atomic_bool cancelled_{false};
    QJsonArray details_;
};
