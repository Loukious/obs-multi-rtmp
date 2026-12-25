#include "tiktok-mobile-output.h"
// Native OBS packet integration adapted from TikTok Live OBS (GPL-3.0-only).
// See data/licenses/tiktok-live-obs.txt for attribution and source revision.
#include "tiktok-live-session.h"
#include "tiktok-chat-dock.h"
#include "tiktok-stats-dock.h"
#include "tiktok-safety.h"
#include "tiktok-tns-reporter.h"
#include "tiktok-native/live_client.hpp"
#include "tiktok-native/anchor_socket.hpp"
#include "tiktok-native/sei_metadata.hpp"
#include "tiktok-native/mobile_profile.hpp"
#include "tiktok-native/client_versions.hpp"
#include "tiktok-native/request_cancellation.hpp"
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <QApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QProgressDialog>
#include <QCryptographicHash>
#include <QSet>
#include <QDialog>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <future>
#include <thread>

namespace {
std::mutex leasesMutex;
QSet<QByteArray> leases;

// Cookie files can be copied/renamed. Reserve the account identifier (or its
// authenticated session when uid_tt is absent), never the file path.
QByteArray AccountKey(const QByteArray& cookies)
{
    for (const auto name : {QByteArray("uid_tt"), QByteArray("sessionid"), QByteArray("sessionid_ss")})
        for (const auto& line : cookies.split('\n')) {
            const auto fields = line.split('\t');
            if (fields.size() >= 7 && fields[5] == name && !fields[6].trimmed().isEmpty())
                return QCryptographicHash::hash(name + ':' + fields[6].trimmed(), QCryptographicHash::Sha256);
        }
    return QCryptographicHash::hash(cookies, QCryptographicHash::Sha256);
}

class NetworkDialog : public QDialog {
    std::atomic_bool* cancelled_;
    QLabel* label_;
    QPushButton* cancel_ = nullptr;
public:
    NetworkDialog(const QString& label, std::atomic_bool* cancelled) :
        QDialog(static_cast<QWidget*>(obs_frontend_get_main_window())), cancelled_(cancelled) {
        setWindowTitle("TikTok"); setWindowModality(Qt::ApplicationModal);
        auto layout = new QVBoxLayout(this);
        label_ = new QLabel(label, this); layout->addWidget(label_);
        if (cancelled_) {
            cancel_ = new QPushButton(obs_module_text("Cancel"), this);
            cancel_->setObjectName("cancelTikTokPreparation"); layout->addWidget(cancel_);
            QObject::connect(cancel_, &QPushButton::clicked, this, [this] { reject(); });
        }
    }
    void reject() override {
        if (cancelled_) { *cancelled_ = true; cancel_->setEnabled(false); label_->setText(obs_module_text("Dual.Cancelling")); }
    }
};
// Keep OBS repainting during HTTP requests. The modal dialog prevents editing
// or deleting the target while Start/Stop holds its configuration.
void WaitForNetwork(const QString &label, const std::function<void()> &work, std::atomic_bool* cancelled = nullptr)
{
    auto result = std::async(std::launch::async, work);
    NetworkDialog progress(label, cancelled);
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &progress, [&] {
        if (result.wait_for(std::chrono::seconds(0)) == std::future_status::ready) progress.accept();
    });
    poll.start(50);
    progress.exec();
    result.get();
}
}

struct TikTokLiveSession::State {
    TikTokStudioLive live;
    TikTokStudioAccountCredentials chatAccount, statsAccount;
    QString chatRoom, chatName, topicId, gameId, gameName;
    HostedSigningServiceConfig signer;
    FrameSignInput frameInput;
    QByteArray startupMetadata;
    // Every client pre-signs a five-minute window per request and refills it once less
    // than a minute remains: desktop signs each second (LIVE Studio's 1 s cadence), mobile
    // the app's 30 s timer ticks, each with its own timestamp and index.
    static constexpr int signWindowSeconds = 300;
    static constexpr int signRefillSeconds = 60;
    static constexpr qint64 mobilePeriodMs = 30000;
    static constexpr int mobileTicksPerRequest = signWindowSeconds * 1000 / mobilePeriodMs;
    // Mobile keeps publishing its newest tick for this long after a refill failure.
    static constexpr qint64 mobileSignatureMaxAgeSeconds = 95;
    qint64 mobileNextTickMs = 0;
    struct Feed {
        State* owner;
        std::unique_ptr<SignedSeiSession> metadata;
        obs_output_t* output;
    };
    std::vector<std::unique_ptr<Feed>> feeds;
    QTimer monitor;
    std::unique_ptr<TikTokSafetyMonitor> safety;
    std::unique_ptr<TikTokTnsReporter> reporter;
    std::atomic_bool cancelled{false}, failed{false}, sending{false};
    std::mutex errorMutex, wakeMutex;
    QString error;
    std::condition_variable wake;
    std::thread heartbeat, signatures;
    bool stopping = false;
    bool adopted = false;
    bool awaitingMedia = false;
    QByteArray accountLease, roomLease;

    bool Reserve(const QByteArray& key, QByteArray& slot) {
        std::lock_guard lock(leasesMutex);
        if (leases.contains(key)) return false;
        leases.insert(key); slot = key; return true;
    }
    void ReleaseLeases() {
        std::lock_guard lock(leasesMutex);
        if (!accountLease.isEmpty()) leases.remove(accountLease);
        if (!roomLease.isEmpty()) leases.remove(roomLease);
        accountLease.clear(); roomLease.clear();
    }

    void Fail(QString message)
    {
        if (message.isEmpty() || cancelled) return;
        std::lock_guard lock(errorMutex);
        if (error.isEmpty()) error = std::move(message);
        failed = true;
    }
    FrameSignBatch SignWindow(qint64 nowMs)
    {
        if (!frameInput.mobile)
            return FrameSignClient::fetch_batch(signer, frameInput, nowMs / 1000, signWindowSeconds, 1, &cancelled, nowMs);
        // Ticks missed during an outage keep their indices, as the app's timer would.
        while (mobileNextTickMs + mobilePeriodMs <= nowMs) {
            mobileNextTickMs += mobilePeriodMs;
            frameInput.signed_index->fetch_add(1);
        }
        const auto first = frameInput.signed_index->load();
        auto batch = FrameSignClient::fetch_mobile_ticks(signer, frameInput, mobileNextTickMs, mobilePeriodMs,
            mobileTicksPerRequest, first, &cancelled);
        // Indices are committed only for signed ticks, so a failed refill can be retried.
        if (batch.valid()) {
            frameInput.signed_index->store(first + batch.signatures.size());
            mobileNextTickMs += batch.signatures.size() * mobilePeriodMs;
        }
        return batch;
    }
    bool Wait(int seconds)
    {
        std::unique_lock lock(wakeMutex);
        return wake.wait_for(lock, std::chrono::seconds(seconds), [this] { return cancelled.load(); });
    }

    static void Packet(obs_output_t *, encoder_packet *packet, encoder_packet_time *, void *opaque)
    {
        auto &feed = *static_cast<Feed *>(opaque);
        auto &state = *feed.owner;
        if (!packet || !packet->data || packet->type != OBS_ENCODER_VIDEO || packet->track_idx != 0 || state.failed)
            return;
        state.sending = true;
        const char *codec = packet->encoder ? obs_encoder_get_codec(packet->encoder) : nullptr;
        if (!codec || (strcmp(codec, "h264") != 0 && strcmp(codec, "hevc") != 0)) {
            state.Fail("TikTok signing requires an H.264 or HEVC video encoder.");
            return;
        }
        QByteArray replacement;
        QString error;
        const auto original = QByteArray::fromRawData(reinterpret_cast<const char *>(packet->data),
            static_cast<qsizetype>(packet->size));
        if (feed.metadata->transform_packet(strcmp(codec, "hevc") == 0 ? SignedVideoCodec::Hevc : SignedVideoCodec::H264,
                original, packet->dts_usec / 1000, static_cast<int>(obs_encoder_get_width(packet->encoder)),
                static_cast<int>(obs_encoder_get_height(packet->encoder)), QDateTime::currentMSecsSinceEpoch(), &replacement, &error)) {
            const auto size = static_cast<size_t>(replacement.size());
            // OBS stores a long reference count immediately before packet data.
            // A new buffer isolates outputs that share the same encoder.
            auto *references = static_cast<long *>(bmalloc(sizeof(long) + size));
            *references = 1;
            std::memcpy(references + 1, replacement.constData(), size);
            encoder_packet changed = *packet;
            changed.data = reinterpret_cast<uint8_t *>(references + 1);
            changed.size = size;
            obs_encoder_packet_release(packet);
            *packet = changed;
        }
        state.Fail(error);
    }
};

TikTokLiveSession::TikTokLiveSession() : state_(std::make_unique<State>())
{
    QObject::connect(&state_->monitor, &QTimer::timeout, this, [this] {
        // OBS holds a mutex during packet callbacks. Stop only from the UI.
        if (state_->failed) {
            state_->monitor.stop();
            for (const auto& feed : state_->feeds) if (feed->output) {
                obs_output_set_last_error(feed->output, Error().toUtf8().constData());
                obs_output_force_stop(feed->output);
            }
        } else if (state_->awaitingMedia) {
            ConfirmStarted();
        }
    });
}

TikTokLiveSession::~TikTokLiveSession() { Stop(); }

bool TikTokLiveSession::Start(const OutputTargetConfig &config, obs_output_t *output,
    std::function<void(const nlohmann::json &)> saveDevices)
{
    return Start(config, std::vector<obs_output_t*>{output}, std::move(saveDevices));
}

bool TikTokLiveSession::Start(const OutputTargetConfig &config, const std::vector<obs_output_t*>& outputs,
    std::function<void(const nlohmann::json &)> saveDevices)
{
    auto &s = *state_;
    if (outputs.size() != (config.UsesDualLayout() ? 2u : 1u) || !s.feeds.empty() || s.stopping) {
        s.Fail("Invalid TikTok output session."); return false;
    }
    for (auto output : outputs) {
        auto encoder = output ? obs_output_get_video_encoder(output) : nullptr;
        const char *codec = encoder ? obs_encoder_get_codec(encoder) : nullptr;
        if (!codec || (strcmp(codec, "h264") != 0 && strcmp(codec, "hevc") != 0)) {
            s.Fail("Choose an H.264 or HEVC encoder for each TikTok output.");
            return false;
        }
    }
    if (outputs.size() == 2 && outputs[0] == outputs[1]) {
        s.Fail("Dual layout requires distinct outputs.");
        return false;
    }
    auto &account = s.live.account;
    account.rapidapi_key = QString::fromStdString(config.rapidApiKey);
    account.signer_api_url = HostedSigningServiceConfig::resolve_url(QString::fromStdString(config.signerApiUrl)).toString();
    account.signer_api_key_header = QString::fromStdString(config.signerApiKeyHeader).trimmed();
    account.mobile = config.tiktokClient == "mobile";
    account.set_preferred_region(config.tiktokRegion);
    const auto devices = config.tiktokDeviceProfiles.is_object() ? config.tiktokDeviceProfiles : nlohmann::json::object();
    const auto profile = devices.contains(config.tiktokClient) && devices[config.tiktokClient].is_object()
        ? devices[config.tiktokClient] : nlohmann::json::object();
    account.device_profile = QJsonDocument::fromJson(QByteArray::fromStdString(profile.dump())).object();
    account.device_id = account.device_profile.value("device_id").toString();
    account.install_id = account.device_profile.value("install_id").toString();
    account.live_studio_version = account.device_profile.value("live_studio_version").toString("1.42.4");
    QString cookieError;
    account.cookie_jar = read_tiktok_cookie_file(QString::fromStdString(config.cookieFilePath), &cookieError);
    if (!cookieError.isEmpty()) { s.Fail(cookieError); return false; }
    s.signer.base_url = HostedSigningServiceConfig::resolve_url(account.signer_api_url);
    s.signer.api_key = account.rapidapi_key;
    s.signer.api_key_header = account.signer_api_key_header;
    if (!s.signer.valid()) { s.Fail("Enter a valid signer URL and API key."); return false; }
    if (!s.Reserve(AccountKey(account.cookie_jar), s.accountLease)) {
        s.Fail("This TikTok account already has a starting or running target."); return false;
    }
    try {
        WaitForNetwork(obs_module_text("Connection.PreparingLive"), [&] {
            TikTokRequestCancellation cancellation(&s.cancelled);
            const auto error = initialize_tiktok_account(account);
            if (!error.isEmpty()) { s.Fail(error); return; }
            QString startError;
            s.live = create_tiktok_live(account, QString::fromStdString(config.streamlabsTitle.empty() ? config.name : config.streamlabsTitle),
                QString::fromStdString(config.tiktokTopicId), QString::fromStdString(config.tiktokGameId), config.streamlabsMatureContent,
                &startError, config.UsesDualLayout(), config.tiktokLiveSettings);
            if (!startError.isEmpty()) { s.Fail(startError); return; }
            if (!s.Reserve("room:" + s.live.room_id.toUtf8(), s.roomLease)) {
                s.live.created_by_us = false;
                s.Fail("This TikTok room is already used by another target."); return;
            }
            s.frameInput.aid = account.mobile ? "1233" : "8311";
            s.frameInput.mobile = account.mobile;
            s.frameInput.mobile_implementation = mobile_is_ios(account.device_profile) ? "ios" : "mobile";
            s.frameInput.sdk_context = mobile_frame_context(account.device_profile);
            s.frameInput.device_id = account.device_id;
            s.frameInput.uid = s.live.owner_user_id;
            s.frameInput.room_id = s.live.room_id;
            SignedSeiConfig sei{s.frameInput.aid, s.frameInput.uid, s.frameInput.device_id, s.frameInput.room_id,
                account.mobile, account.mobile && mobile_is_ios(account.device_profile)};
            s.frameInput.signed_index->store(1);
            const auto signingMs = QDateTime::currentMSecsSinceEpoch();
            s.startupMetadata.clear();
            if (account.mobile) {
                auto startupInput = s.frameInput;
                startupInput.frame_type = "1";
                const auto startup = FrameSignClient::fetch_batch(s.signer, startupInput, signingMs / 1000, 1, 1, &s.cancelled, signingMs);
                if (!startup.valid()) { s.Fail(startup.error); return; }
                const auto result = startup.signatures.first();
                if (result.frame_type != "1") { s.Fail("The signer returned invalid mobile startup metadata."); return; }
                s.startupMetadata = result.compact_json();
            }
            // The mobile timer's first periodic tick fires immediately (interval(0, 30 s)).
            s.mobileNextTickMs = signingMs;
            const auto batch = s.SignWindow(signingMs);
            if (!batch.valid()) { s.Fail(batch.error); return; }
            for (auto output : outputs) {
                auto feed = std::make_unique<State::Feed>();
                feed->owner = &s;
                feed->output = output;
                feed->metadata = std::make_unique<SignedSeiSession>(sei);
                feed->metadata->merge_signatures(batch.signatures);
                s.feeds.push_back(std::move(feed));
            }
        }, &s.cancelled);
    } catch (const std::exception &error) { s.Fail("TikTok session preparation failed: " + QString::fromUtf8(error.what())); }
    if (account.has_device() || (account.mobile && !account.device_profile.isEmpty())) {
        auto saved = devices;
        auto updated = nlohmann::json::parse(QJsonDocument(account.device_profile).toJson(QJsonDocument::Compact).constData());
        updated["device_id"] = account.device_id.toStdString();
        updated["install_id"] = account.install_id.toStdString();
        if (!account.mobile) updated["live_studio_version"] = account.live_studio_version.toStdString();
        saved[config.tiktokClient] = updated;
        if (saveDevices) saveDevices(saved);
    }
    if (s.cancelled) {
        std::lock_guard lock(s.errorMutex);
        s.error = obs_module_text("Dual.Cancelled"); s.failed = true;
    }
    if (s.failed) { Stop(); return false; }
    s.chatRoom = s.live.room_id;
    s.chatName = config.name.empty() ? s.live.account.username : QString::fromStdString(config.name);
    s.topicId = QString::fromStdString(config.tiktokTopicId);
    s.gameId = QString::fromStdString(config.tiktokGameId);
    s.gameName = QString::fromStdString(config.tiktokGameName);
    s.statsAccount = s.live.account;
    // The chat request uses Studio identity even for a mobile-created LIVE.
    s.chatAccount = s.live.account;
    if (s.chatAccount.mobile) {
        const auto pc = devices.value("pc", nlohmann::json::object());
        s.chatAccount.mobile = false;
        s.chatAccount.device_profile = QJsonDocument::fromJson(QByteArray::fromStdString(pc.dump())).object();
        s.chatAccount.device_id = s.chatAccount.device_profile.value("device_id").toString();
        s.chatAccount.install_id = s.chatAccount.device_profile.value("install_id").toString();
        s.chatAccount.live_studio_version = s.chatAccount.device_profile.value("live_studio_version").toString("1.42.4");
        s.chatAccount.live_webcast_host.clear();
    }
    for (const auto &feed : s.feeds) {
        auto *settings = obs_output_get_settings(feed->output);
        obs_data_set_string(settings, TikTokStartupMetadataSetting, s.startupMetadata.constData());
        if (s.live.account.mobile) {
            const auto &profile = s.live.account.device_profile;
            const auto fp = profile.value("fingerprint").toObject();
            const bool ios = mobile_is_ios(profile);
            obs_data_set_string(settings, TikTokMetadataPlatformSetting, ios ? "ios" : "android");
            const auto model = fp.value("model").toString().toUtf8();
            const auto osVer = fp.value("os_version").toString().toUtf8();
            if (!model.isEmpty()) obs_data_set_string(settings, TikTokMetadataModelSetting, model.constData());
            if (!osVer.isEmpty()) obs_data_set_string(settings, TikTokMetadataOsVersionSetting, osVer.constData());
            // Lyrax labels onMetaData with its own version; follow the published release.
            const auto mediaSdk = ios ? QByteArray() : tiktok_android_release_value(
                mobile_profile_defaults(profile).value("app_version").toString(), "media_sdk_version").toUtf8();
            obs_data_set_string(settings, TikTokMetadataSdkVersionSetting, mediaSdk.constData());
        }
        obs_output_update(feed->output, settings);
        obs_data_release(settings);
    }
    {
        auto context = MakeTikTokSafetyContext(config);
        context.account = s.live.account; context.userId = s.live.owner_user_id; context.roomId = s.live.room_id;
        RegisterLiveTikTokSafetyContext(s.live.room_id, context);
        if (config.monitorTikTokViolations)
            s.safety = std::make_unique<TikTokSafetyMonitor>(std::move(context));
    }
    if (!s.live.account.mobile)
        s.reporter = std::make_unique<TikTokTnsReporter>(s.live, outputs, QString::fromStdString(config.tiktokTopicId),
            QString::fromStdString(config.tiktokGameId), QString::fromStdString(config.tiktokGameName));
    for (const auto& feed : s.feeds) obs_output_add_packet_callback(feed->output, State::Packet, feed.get());
    s.monitor.start(250);
    s.heartbeat = std::thread([&s] {
        TikTokRequestCancellation cancel(&s.cancelled);
        int failures = 0;
        // LIVE Studio sends a heartbeat every 5 seconds. TikTok 48.3.3 has no prepare ping: its
        // first one says living once the push runs; after it, the app's LIVE room socket carries
        // the anchor status every 30 s (HTTP /webcast/room/uplink/ while the socket is down).
        const bool studio = !s.live.account.mobile;
        const bool android = s.live.account.mobile && !mobile_is_ios(s.live.account.device_profile);
        // TikTok iOS pings every 15 s (ping_room_interval) for the whole LIVE.
        while (!s.Wait(studio ? 5 : android ? 1 : 15)) {
            if (android && !s.sending) continue;
            try {
                auto error = ping_tiktok_live(s.live, s.sending ? 2 : 1);
                if (error.isEmpty()) failures = 0;
                else if (++failures >= (studio ? 6 : 3)) { s.Fail("TikTok heartbeat failed: " + error); return; }
                if (android && error.isEmpty()) {
                    tiktok_anchor::RunTikTokAnchorSocket(s.live, s.cancelled);
                    return;
                }
                if (android && s.Wait(5)) return;     // retry the first ping a few seconds later
            } catch (...) { s.Fail("TikTok heartbeat failed."); return; }
        }
    });
    s.signatures = std::thread([&s] {
        // Same policy for every client: refill the pre-signed window once less than a minute
        // remains, retry a failed refill every 5 s, and stop only when nothing current is left.
        const qint64 maxAge = s.frameInput.mobile ? State::mobileSignatureMaxAgeSeconds : 0;
        while (!s.Wait(1)) {
            const auto nowMs = QDateTime::currentMSecsSinceEpoch();
            const auto now = nowMs / 1000;
            const auto last = s.feeds.front()->metadata->cache_last_timestamp();
            if (last > now + State::signRefillSeconds) continue;
            try {
                const auto batch = s.SignWindow(nowMs);
                if (batch.valid()) {
                    for (const auto& feed : s.feeds) feed->metadata->merge_signatures(batch.signatures);
                } else {
                    if (last < now - maxAge) { s.Fail(batch.error); return; }
                    if (s.Wait(5)) return;
                }
            } catch (...) { s.Fail("TikTok frame signing failed."); return; }
        }
    });
    return true;
}

void TikTokLiveSession::Stop()
{
    auto &s = *state_;
    if (s.stopping) return;
    s.stopping = true;
    s.monitor.stop();
    if (s.adopted) {
        RemoveTikTokChatRoom(s.chatRoom);
        RemoveTikTokStatsRoom(s.chatRoom);
        UnregisterLiveTikTokSafetyContext(s.chatRoom);
    }
    if (s.reporter) s.reporter->Stop();
    if (s.safety) {
        if (s.adopted) FinishTikTokSafety(std::move(s.safety));
        else s.safety.reset();
    }
    for (const auto& feed : s.feeds) if (feed->output) {
        obs_output_remove_packet_callback(feed->output, State::Packet, feed.get());
        feed->output = nullptr;
    }
    s.cancelled = true;
    s.wake.notify_all();
    if (!s.heartbeat.joinable() && !s.signatures.joinable() && s.live.room_id.isEmpty()) { s.ReleaseLeases(); return; }
    try {
        WaitForNetwork(obs_module_text("Connection.EndingLive"), [&] {
            if (s.reporter) s.reporter->Wait();
            if (s.heartbeat.joinable()) s.heartbeat.join();
            if (s.signatures.joinable()) s.signatures.join();
            auto error = (s.live.created_by_us || s.adopted) ? end_tiktok_live(s.live) : QString();
            if (!error.isEmpty()) {
                std::lock_guard lock(s.errorMutex);
                s.error += (s.error.isEmpty() ? QString() : "\n") +
                    QStringLiteral("Could not confirm that TikTok ended the LIVE. Check TikTok. ") + error;
            }
        });
    } catch (...) {
        if (s.heartbeat.joinable()) s.heartbeat.join();
        if (s.signatures.joinable()) s.signatures.join();
    }
    s.ReleaseLeases();
}

QString TikTokLiveSession::Error() const
{
    std::lock_guard lock(state_->errorMutex);
    auto error = state_->error;
    if (!state_->signer.api_key.isEmpty()) error.replace(state_->signer.api_key, "<redacted>");
    return error;
}
void TikTokLiveSession::ConfirmStarted() {
    auto& s = *state_;
    if (s.adopted || s.stopping || s.failed) return;
    // Mobile capture starts before the FLV headers can be written. Adopt the
    // LIVE only after every transport has successfully written media.
    s.awaitingMedia = s.live.account.mobile &&
        std::any_of(s.feeds.begin(), s.feeds.end(),
            [](const auto& feed) { return obs_output_get_total_bytes(feed->output) == 0; });
    if (s.awaitingMedia) return;
    s.adopted = true;
    AddTikTokChatRoom(s.chatRoom, s.chatName, s.chatAccount);
    AddTikTokStatsRoom(s.chatRoom, s.chatName, s.statsAccount, s.live.owner_user_id, s.topicId, s.gameId, s.gameName);
    if (s.safety) s.safety->Start();
    if (s.reporter) s.reporter->Start();
}
void TikTokLiveSession::CancelPreparation() { state_->cancelled = true; state_->wake.notify_all(); }
std::string TikTokLiveSession::Server(bool landscape) const { return (landscape ? state_->live.dual_server : state_->live.server).toStdString(); }
std::string TikTokLiveSession::Key(bool landscape) const { return (landscape ? state_->live.dual_key : state_->live.key).toStdString(); }
