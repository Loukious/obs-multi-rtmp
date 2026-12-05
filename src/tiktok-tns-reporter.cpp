#include "tiktok-tns-reporter.h"
#include "tiktok-native/request_cancellation.hpp"

#include <obs.h>
#include <util/base.h>
#include <QDateTime>
#include <QJsonObject>
#include <algorithm>

namespace {
constexpr int MaxObservations = 300;

static QJsonObject MakeTestObservation()
{
    return {
        {"record_time", QDateTime::currentMSecsSinceEpoch()},
        {"micro_sound", 100},
        {"user_mute", 0},
        {"has_microphones", true},
        {"video_input", false},
        {"browser_url", QJsonArray{}},
        {"game_program", QJsonArray{}},
        {"browser_info", QJsonObject{
            {"single_browser_info", QJsonArray{}},
            {"total_cover_ratio", 0.0}
        }}
    };
}
}

TikTokTnsReporter::TikTokTnsReporter(TikTokStudioLive live, std::vector<obs_output*> outputs, QString topicId, QString gameId, QString gameName)
    : live_(std::move(live)), topicId_(std::move(topicId)), gameId_(std::move(gameId)),
      gameName_(std::move(gameName)), outputs_(std::move(outputs))
{
    connect(&timer_, &QTimer::timeout, this, [this] { Tick(); });
}

TikTokTnsReporter::~TikTokTnsReporter()
{
    Stop();
    Wait();
}

void TikTokTnsReporter::Start()
{
    settings_ = std::async(std::launch::async, [this] {
        TikTokRequestCancellation cancel(&cancelled_);
        auto intervals = fetch_tiktok_tns_intervals(live_);
        auto gamePrograms = lookup_tiktok_tns_game_programs(topicId_, gameId_, gameName_);
        return Setup{intervals, std::move(gamePrograms)};
    });
    timer_.start(1000);
    Tick();
}

void TikTokTnsReporter::Stop()
{
    cancelled_ = true;
    timer_.stop();
    details_ = {};
}

void TikTokTnsReporter::Wait()
{
    if (settings_.valid()) settings_.wait();
    if (request_.valid()) request_.wait();
}

void TikTokTnsReporter::AppendObservation()
{
    if (details_.size() >= MaxObservations) details_.removeFirst();
    auto observation = MakeTestObservation();
    observation["game_program"] = gamePrograms_;
    details_.append(observation);
}

void TikTokTnsReporter::Tick()
{
    const auto active = [](auto* output) { return obs_output_active(output) && !obs_output_reconnecting(output); };
    if (!std::all_of(outputs_.begin(), outputs_.end(), active)) {
        batchAge_.invalidate();
        details_ = {};
        return;
    }
    if (!batchAge_.isValid()) batchAge_.start();
    if (settings_.valid() && settings_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto setup = settings_.get();
        intervals_ = setup.intervals;
        gamePrograms_ = std::move(setup.gamePrograms);
    }

    if (settings_.valid()) return;
    const auto elapsed = batchAge_.elapsed();
    if (elapsed >= intervals_.collectMs) AppendObservation();
    if (elapsed < intervals_.reportMs || details_.isEmpty()) return;
    if (request_.valid() && request_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;

    QJsonArray details;
    details.swap(details_);
    batchAge_.restart();
    request_ = std::async(std::launch::async, [this, details = std::move(details)] {
        TikTokRequestCancellation cancel(&cancelled_);
        if (!report_tiktok_tns(live_, details) && !cancelled_)
            blog(LOG_WARNING, "[obs-multi-rtmp] TikTok LIVE source report failed.");
    });
}
