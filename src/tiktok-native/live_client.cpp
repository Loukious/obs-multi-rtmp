// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors
// Adapted for obs-multi-rtmp: synchronous session API and Android support.
#include "live_client.hpp"
#include "live_chat.hpp"
#include <QTimeZone>
#include "tiktok_request_signer.hpp"
#include "tiktok_studio_device.hpp"
#include "tiktok_studio_session.hpp"
#include "mobile_profile.hpp"
#include "client_versions.hpp"
#include "mobile_device.hpp"
#include "sdk_session_store.hpp"
#include "request_cancellation.hpp"
#include "http_fixture.hpp"
#include "http_retry.hpp"
#include "domain_routing.hpp"
#include "passport_token.hpp"
#include "api_error.hpp"
#include "qr_login.hpp"
#include "tiktok_studio_qr.hpp"
#include <curl/curl.h>
#include <brotli/decode.h>
#include <zlib.h>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLibrary>
#include <QLocale>
#include <QRandomGenerator>
#include <QTimeZone>
#include <QUrlQuery>
#include <QUuid>
#include <QSet>
#include <QFile>
#include <QHash>
#include <QDir>
#include <QElapsedTimer>
#include <QTemporaryFile>
#include <algorithm>
#include <limits>
#include <optional>
#include <mutex>
namespace {
using Params = QList<QPair<QString, QString>>;
using Headers = QList<QPair<QByteArray, QByteArray>>;
constexpr qsizetype http_response_limit = 16 * 1024 * 1024;
// The release whose security SDK the signing API reproduces.
constexpr auto minimum_studio_version = "1.42.4";
struct HttpResult {
	long status = 0;
	QByteArray body;
	QString error;
	CURLcode curl_code = CURLE_OK;
	bool overflow = false;
	QByteArray content_encoding;
	// TNC's config etag and A/B-test list, which TTNet sends again on websocket handshakes.
	QByteArray ss_etag, tnc_abtest;
	// A passport token the server issued (the app's TokenFactory keeps it), and device guard's verdict.
	QByteArray tt_token, device_guard_result;
	// The device guard's sign-up reply (iOS sends it as this header; Android in the JSON body).
	QByteArray device_guard_server_data;
};

size_t record_content_encoding(char *data, size_t size, size_t count, void *user_data)
{
	const QByteArray line(data, static_cast<qsizetype>(size * count));
	const QByteArray lower = line.toLower();
	auto *result = static_cast<HttpResult *>(user_data);
	if (lower.startsWith("content-encoding:"))
		result->content_encoding = line.mid(17).trimmed().toLower();
	else if (lower.startsWith("x-ss-etag:"))
		result->ss_etag = line.mid(10).trimmed().left(256);
	else if (lower.startsWith("x-tt-tnc-abtest:"))
		result->tnc_abtest = line.mid(16).trimmed().left(4096);
	else if (lower.startsWith("x-tt-token:"))
		result->tt_token = line.mid(11).trimmed().left(4096);
	else if (lower.startsWith("tt-device-guard-result:"))
		result->device_guard_result = line.mid(23).trimmed().left(32);
	else if (lower.startsWith("tt-device-guard-server-data:"))
		result->device_guard_server_data = line.mid(28).trimmed().left(8192);
	return size * count;
}

// A response body in the content encoding the server named: gzip and deflate through zlib, br through
// the vendored Brotli decoder. Empty with *ok false when it cannot be decoded within the response limit.
QByteArray decode_content(const QByteArray &body, const QByteArray &encoding, bool *ok)
{
	*ok = true;
	if (encoding.isEmpty() || encoding == "identity" || body.isEmpty())
		return body;
	QByteArray out;
	if (encoding == "br") {
		BrotliDecoderState *state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
		if (!state) { *ok = false; return {}; }
		size_t available_in = static_cast<size_t>(body.size());
		const auto *next_in = reinterpret_cast<const uint8_t *>(body.constData());
		BrotliDecoderResult result = BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
		while (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
			uint8_t chunk[16384];
			size_t available_out = sizeof(chunk);
			uint8_t *next_out = chunk;
			result = BrotliDecoderDecompressStream(state, &available_in, &next_in, &available_out, &next_out, nullptr);
			out.append(reinterpret_cast<const char *>(chunk), static_cast<qsizetype>(sizeof(chunk) - available_out));
			if (out.size() > http_response_limit) { result = BROTLI_DECODER_RESULT_ERROR; break; }
		}
		BrotliDecoderDestroyInstance(state);
		*ok = result == BROTLI_DECODER_RESULT_SUCCESS;
		return *ok ? out : QByteArray();
	}
	if (encoding != "gzip" && encoding != "x-gzip" && encoding != "deflate") { *ok = false; return {}; }
	// gzip: zlib's gzip wrapper; deflate: the zlib wrapper, or raw deflate as some servers send it.
	for (const int window : encoding == "deflate" ? QList<int>{MAX_WBITS, -MAX_WBITS} : QList<int>{16 + MAX_WBITS}) {
		z_stream stream{};
		if (inflateInit2(&stream, window) != Z_OK) continue;
		stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(body.constData()));
		stream.avail_in = static_cast<uInt>(body.size());
		out.clear();
		int status = Z_OK;
		while (status == Z_OK) {
			char chunk[16384];
			stream.next_out = reinterpret_cast<Bytef *>(chunk);
			stream.avail_out = sizeof(chunk);
			status = inflate(&stream, Z_NO_FLUSH);
			out.append(chunk, static_cast<qsizetype>(sizeof(chunk) - stream.avail_out));
			if (out.size() > http_response_limit) { status = Z_MEM_ERROR; break; }
		}
		inflateEnd(&stream);
		if (status == Z_STREAM_END) return out;
	}
	*ok = false;
	return {};
}

size_t append_response(char *data, size_t size, size_t count, void *user_data)
{
	auto *result = static_cast<HttpResult *>(user_data);
	const size_t bytes = size * count;
	if (bytes > static_cast<size_t>(http_response_limit) ||
		result->body.size() > http_response_limit - static_cast<qsizetype>(bytes)) {
		result->overflow = true;
		return 0;
	}
	result->body.append(data, static_cast<qsizetype>(bytes));
	return bytes;
}

class CurlSession final {
public:
	explicit CurlSession(const QByteArray &cookie_jar = {}) : handle_(curl_easy_init())
	{
		if (!handle_)
			return;
		curl_easy_setopt(handle_, CURLOPT_COOKIEFILE, "");
		for (const QByteArray &line : cookie_jar.split('\n')) {
			if (!line.trimmed().isEmpty())
				curl_easy_setopt(handle_, CURLOPT_COOKIELIST, line.constData());
		}
	}

	~CurlSession()
	{
		if (handle_)
			curl_easy_cleanup(handle_);
	}

	CurlSession(const CurlSession &) = delete;
	CurlSession &operator=(const CurlSession &) = delete;

	[[nodiscard]] bool valid() const { return handle_ != nullptr; }

	HttpResult request(const QByteArray &method, const QByteArray &url, const Headers &headers,
		const QByteArray &body, const QByteArray &user_agent, long timeout_ms = 20000)
	{
		HttpResult result;
		if (tiktok_cancel_requested()) { result.error = "TikTok request cancelled."; return result; }
		if (!handle_) {
			result.error = QStringLiteral("libcurl could not create a TikTok request.");
			return result;
		}
		const QUrl parsed = QUrl::fromEncoded(url);
		if (parsed.scheme() != QStringLiteral("https") || parsed.host().isEmpty()) {
			result.error = QStringLiteral("TikTok returned an invalid HTTPS endpoint.");
			return result;
		}

		QByteArray target = url;
		curl_slist *connect_to = nullptr;
#ifdef TIKTOK_NATIVE_TESTING
		if (tiktok_http_loopback_port) {
			target.replace(0, 5, "http");
			connect_to = curl_slist_append(nullptr, ("::127.0.0.1:" + QByteArray::number(tiktok_http_loopback_port)).constData());
			curl_easy_setopt(handle_, CURLOPT_CONNECT_TO, connect_to);
			curl_easy_setopt(handle_, CURLOPT_PROXY, "");
		} else {
		const auto mock = fixture_request(method, parsed, headers, body);
		result.status = mock.status;
		result.body = mock.body;
		result.error = mock.error;
		result.curl_code = mock.curl_code;
		result.ss_etag = mock.headers.value("x-ss-etag");
		result.tnc_abtest = mock.headers.value("x-tt-tnc-abtest");
		result.tt_token = mock.headers.value("x-tt-token");
		result.device_guard_result = mock.headers.value("tt-device-guard-result");
		result.device_guard_server_data = mock.headers.value("tt-device-guard-server-data");
		if (result.error.isEmpty() && mock.curl_code != CURLE_OK)
			result.error = QString::fromLatin1(curl_easy_strerror(mock.curl_code));
        for (const auto& line : mock.cookie_jar.split('\n'))
            if (!line.trimmed().isEmpty()) curl_easy_setopt(handle_, CURLOPT_COOKIELIST, line.constData());
		return result;
		}
#endif

		curl_slist *header_list = nullptr;
		const QByteArray jar = cookies();
		QByteArray cookie_header;
		bool has_cookie_header = false;
		for (const auto &[name, value] : headers) {
			if (name.compare("Cookie", Qt::CaseInsensitive) == 0) {
				has_cookie_header = true;
				cookie_header = value;
				continue;
			}
			header_list = curl_slist_append(header_list, (value.isEmpty() ? name + ":" : name + ": " + value).constData());
		}
		if (!has_cookie_header && is_tiktok_session_host(parsed.host()))
			cookie_header = tiktok_session_cookie_header(jar);
		// libcurl sends the jar's cookies for this host itself. A "Cookie" entry in the header
		// list would go out as a second Cookie header; CURLOPT_COOKIE is merged into the first.
		const QByteArray additional = tiktok_additional_cookies(cookie_header, jar, parsed);
		curl_easy_setopt(handle_, CURLOPT_COOKIE, additional.isEmpty() ? nullptr : additional.constData());
		curl_easy_setopt(handle_, CURLOPT_URL, target.constData());
		curl_easy_setopt(handle_, CURLOPT_HTTPHEADER, header_list);
		curl_easy_setopt(handle_, CURLOPT_USERAGENT, user_agent.constData());
		curl_easy_setopt(handle_, CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(handle_, CURLOPT_SSL_VERIFYPEER, 1L);
		curl_easy_setopt(handle_, CURLOPT_SSL_VERIFYHOST, 2L);
		curl_easy_setopt(handle_, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
		curl_easy_setopt(handle_, CURLOPT_TIMEOUT_MS, timeout_ms);
		curl_easy_setopt(handle_, CURLOPT_ACCEPT_ENCODING, "");
		// A request that names its own Accept-Encoding (TikTok's Android app, LIVE Studio) is decoded here:
		// OBS's libcurl is built without zlib or Brotli, so it can decode neither gzip nor br.
		const bool decode_here = std::any_of(headers.begin(), headers.end(), [](const auto &header) {
			return header.first.compare("Accept-Encoding", Qt::CaseInsensitive) == 0; });
		curl_easy_setopt(handle_, CURLOPT_HTTP_CONTENT_DECODING, decode_here ? 0L : 1L);
		curl_easy_setopt(handle_, CURLOPT_HEADERFUNCTION, record_content_encoding);
		curl_easy_setopt(handle_, CURLOPT_HEADERDATA, &result);
		curl_easy_setopt(handle_, CURLOPT_WRITEFUNCTION, append_response);
		curl_easy_setopt(handle_, CURLOPT_WRITEDATA, &result);
		curl_easy_setopt(handle_, CURLOPT_NOSIGNAL, 1L);
		if (method == "POST") {
			curl_easy_setopt(handle_, CURLOPT_POST, 1L);
			curl_easy_setopt(handle_, CURLOPT_POSTFIELDS, body.isEmpty() ? "" : body.constData());
			curl_easy_setopt(handle_, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
		} else {
			curl_easy_setopt(handle_, CURLOPT_HTTPGET, 1L);
		}
		set_tiktok_request_cancellation(handle_);
		const CURLcode code = curl_easy_perform(handle_);
		result.curl_code = code;
		if (code != CURLE_OK)
			result.error = result.overflow ? QStringLiteral("TikTok returned an oversized response.")
				: QString::fromLatin1(curl_easy_strerror(code));
		if (code == CURLE_OK && decode_here) {
			bool decoded = false;
			result.body = decode_content(result.body, result.content_encoding, &decoded);
			if (!decoded) {
				result.curl_code = CURLE_BAD_CONTENT_ENCODING;
				result.error = QStringLiteral("TikTok returned a response that could not be decoded.");
			}
		}
		curl_easy_getinfo(handle_, CURLINFO_RESPONSE_CODE, &result.status);
		curl_slist_free_all(header_list);
		if (connect_to) {
			curl_easy_setopt(handle_, CURLOPT_CONNECT_TO, nullptr);
			curl_slist_free_all(connect_to);
		}
		return result;
	}

	[[nodiscard]] QByteArray cookies() const
	{
		QByteArray result;
		if (!handle_)
			return result;
		curl_slist *cookies = nullptr;
		if (curl_easy_getinfo(handle_, CURLINFO_COOKIELIST, &cookies) != CURLE_OK)
			return result;
		for (curl_slist *item = cookies; item; item = item->next) {
			if (!item->data)
				continue;
			if (!result.isEmpty())
				result += '\n';
			result += item->data;
		}
		curl_slist_free_all(cookies);
		return result;
	}

private:
	CURL *handle_ = nullptr;
};

QByteArray encode_params(const Params &params)
{
	QByteArray query;
	for (const auto &[name, value] : params)
	{
		if (!query.isEmpty()) query += '&';
		query += QUrl::toPercentEncoding(name) + '=' + QUrl::toPercentEncoding(value);
	}
	return query;
}

// As axios, LIVE Studio's HTTP client, encodes a query: "+" for a space, and !'()*:$, as they are.
QByteArray axios_query(const Params &params)
{
	QByteArray query;
	for (const auto &[name, value] : params) {
		if (!query.isEmpty()) query += '&';
		query += QUrl::toPercentEncoding(name) + '=' + QUrl::toPercentEncoding(value, "!'()*:$,").replace("%20", "+");
	}
	return query;
}

// As TikTok's Android app encodes a query (Android's Uri.encode): letters, digits and -_.!~*'() stay,
// everything else is escaped, a space as %20.
QByteArray android_query(const Params &params)
{
	QByteArray query;
	for (const auto &[name, value] : params) {
		if (!query.isEmpty()) query += '&';
		query += QUrl::toPercentEncoding(name, "!*'()") + '=' + QUrl::toPercentEncoding(value, "!*'()");
	}
	return query;
}

QByteArray request_url(const QString &base, const QByteArray &query)
{
	QByteArray url = base.toUtf8();
	if (!query.isEmpty())
		url += (url.contains('?') ? '&' : '?') + query;
	return url;
}

QString random_text(int length, const QByteArray &alphabet)
{
	QString result;
	result.reserve(length);
	for (int index = 0; index < length; ++index)
		result += QLatin1Char(alphabet.at(QRandomGenerator::global()->bounded(alphabet.size())));
	return result;
}

QList<int> version_parts(const QString &version)
{
	QList<int> parts;
	for (const QString &part : version.split(QLatin1Char('.')))
		parts.push_back(part.toInt());
	while (parts.size() < 3)
		parts.push_back(0);
	return parts.mid(0, 3);
}

QString normalized_version(const QString &candidate)
{
	const QList<int> found = version_parts(candidate);
	const QList<int> minimum = version_parts(QString::fromLatin1(minimum_studio_version));
	return std::lexicographical_compare(found.begin(), found.end(), minimum.begin(), minimum.end())
		? QString::fromLatin1(minimum_studio_version) : candidate;
}

QString studio_browser_version(const QString &version)
{
	const QString release = normalized_version(version);
	// Read from the installed releases: 1.40.2 has rc.0 and 1.42.4 has rc.16.
	const QString electron = version_parts(release) >= QList<int>{1, 42, 4} ? QStringLiteral("39.5.1-rc.16")
		: QStringLiteral("39.5.1-rc.0");
	return QStringLiteral("5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
		"(KHTML, like Gecko) TikTokLIVEStudio/%1 Chrome/142.0.7444.48 "
		"Electron/%2 TTElectron/%2 Safari/537.36").arg(release, electron);
}

// The locale Electron's app.getLocale() reports: Chromium ships one locale per language,
// with regional variants only for these.
QString studio_locale()
{
	const QString name = QLocale::system().name();
	const QString language = name.section(QLatin1Char('_'), 0, 0).toLower();
	const QString country = name.section(QLatin1Char('_'), 1, 1).toUpper();
	if (language == "en") {
		static const QStringList british{"GB", "AU", "NZ", "IE", "IN", "ZA"};
		return british.contains(country) ? QStringLiteral("en-GB") : QStringLiteral("en-US");
	}
	if (language == "es") return country.isEmpty() || country == "ES" ? QStringLiteral("es") : QStringLiteral("es-419");
	if (language == "pt") return country == "PT" ? QStringLiteral("pt-PT") : QStringLiteral("pt-BR");
	if (language == "zh") return country == "TW" || country == "HK" || country == "MO"
		? QStringLiteral("zh-TW") : QStringLiteral("zh-CN");
	return language.size() == 2 || language.size() == 3 ? language : QStringLiteral("en-US");
}

QByteArray studio_user_agent(const QString &version)
{
	return QByteArray("Mozilla/") + studio_browser_version(version).toUtf8();
}

// What the login page (a TikTok web page inside LIVE Studio) sends.
Headers login_page_headers()
{
	return {{"Accept", "application/json, text/plain, */*"},
		{"Accept-Language", "en-US"}, {"Sec-CH-UA", "\"Not_A Brand\";v=\"99\", \"Chromium\";v=\"142\""},
		{"Sec-CH-UA-Mobile", "?0"}, {"Sec-CH-UA-Platform", "\"Windows\""},
		{"Sec-Fetch-Dest", "empty"}, {"Sec-Fetch-Mode", "cors"},
		{"Sec-Fetch-Site", "cross-site"}, {"Sec-Fetch-Storage-Access", "active"},
		{"X-SS-DP", ""}, {"sdk_aid", "8311"}};
}

// A LIVE API reply in protobuf (asked for with response-format: protobuf), in the JSON reply's shape. The
// envelope (Android's ProtoResponse; the same server): 1 header {1 status_code, 2/3/4/6 strings, 5 now}, 2 body;
// the body is UpdateStatusResponse {1 data {1 end_reason, 2 status_not_match, 3 go_live_distribution}}. Which
// header string is the error message is not established: the first non-empty one becomes data.message.
QJsonObject decode_protobuf_status(const QByteArray &body, bool *ok)
{
	*ok = false;
	const auto fields = [](const QByteArray &data, bool *valid) {
		QMultiMap<int, QVariant> out;
		qsizetype at = 0;
		const auto varint = [&](quint64 *value) {
			*value = 0;
			for (int shift = 0; shift < 64 && at < data.size(); shift += 7) {
				const auto byte = static_cast<uchar>(data.at(at++));
				*value |= quint64(byte & 127) << shift;
				if (!(byte & 128)) return true;
			}
			return false;
		};
		*valid = true;
		while (at < data.size()) {
			quint64 tag = 0, value = 0;
			if (!varint(&tag) || (tag >> 3) == 0) { *valid = false; break; }
			const int wire = int(tag & 7);
			if (wire == 0) { if (!varint(&value)) { *valid = false; break; } out.insert(int(tag >> 3), QVariant::fromValue(value)); }
			else if (wire == 2) {
				if (!varint(&value) || value > quint64(data.size() - at)) { *valid = false; break; }
				out.insert(int(tag >> 3), data.mid(at, qsizetype(value)));
				at += qsizetype(value);
			} else if (wire == 1 || wire == 5) { at += wire == 1 ? 8 : 4; if (at > data.size()) { *valid = false; break; } }
			else { *valid = false; break; }
		}
		return out;
	};
	bool valid = false;
	const auto envelope = fields(body, &valid);
	if (!valid || !envelope.contains(1)) return {};
	const auto header = fields(envelope.value(1).toByteArray(), &valid);
	if (!valid || !header.contains(1)) return {};
	QJsonObject result{{"status_code", qint64(header.value(1).toULongLong())},
		{"extra", QJsonObject{{"now", qint64(header.value(5).toULongLong())}}}};
	QJsonObject data;
	if (envelope.contains(2)) {
		const auto inner = fields(envelope.value(2).toByteArray(), &valid);
		if (valid && inner.contains(1)) {
			const auto values = fields(inner.value(1).toByteArray(), &valid);
			const char *names[] = {nullptr, "end_reason", "status_not_match", "go_live_distribution"};
			for (int number = 1; valid && number <= 3; ++number)
				if (values.contains(number) && values.value(number).typeId() != QMetaType::QByteArray)
					data.insert(names[number], qint64(values.value(number).toULongLong()));
		}
	}
	if (header.value(1).toULongLong() != 0)
		for (const int number : {2, 3, 4, 6})
			if (!header.value(number).toByteArray().isEmpty()) { data.insert("message", QString::fromUtf8(header.value(number).toByteArray())); break; }
	result.insert("data", data);
	*ok = true;
	return result;
}

QJsonObject response_object(const HttpResult &response, const QString &action, QString *error)
{
	QJsonParseError parse_error;
	const QJsonDocument document = QJsonDocument::fromJson(response.body, &parse_error);
	// TikTok occasionally closes a successful response before satisfying the
	// advertised Content-Length. libcurl reports CURLE_PARTIAL_FILE even when
	// the complete JSON object has already arrived; use it only when parsing
	// proves that the body is intact.
	const bool usable_partial_response = response.curl_code == CURLE_PARTIAL_FILE &&
		response.status >= 200 && response.status < 300 && parse_error.error == QJsonParseError::NoError &&
		document.isObject();
	if (!response.error.isEmpty() && !usable_partial_response) {
		*error = QStringLiteral("%1 failed: %2").arg(action, response.error);
		return {};
	}
	if (response.status < 200 || response.status >= 300) {
		const auto detail = tiktok_api_message(document.object());
		*error = detail.isEmpty() ? QStringLiteral("%1 failed (HTTP %2).").arg(action).arg(response.status)
			: QStringLiteral("%1 failed: %2 (HTTP %3).").arg(action, detail).arg(response.status);
		return {};
	}
	if (!document.isObject()) {
		*error = QStringLiteral("%1 returned invalid JSON.").arg(action);
		return {};
	}
	return document.object();
}

QString webcast_error(const QJsonObject &payload, const QString &action)
{
	QString status = payload.value(QStringLiteral("status_code")).toVariant().toString();
    const auto nestedStatus = payload.value("data").toObject().value("error_code").toVariant().toString();
    if (!nestedStatus.isEmpty() && nestedStatus != "0") status = nestedStatus;
    if (status.isEmpty() && payload.value("success").isBool() && !payload.value("success").toBool()) status = "unsuccessful";
	if (status.isEmpty() || status == QStringLiteral("0") || status == QStringLiteral("4003150"))
		return {};
	const auto message = tiktok_api_message(payload);
	return message.isEmpty() ? QStringLiteral("%1 failed (TikTok status %2).").arg(action, status)
		: QStringLiteral("%1 failed: %2 (TikTok status %3).").arg(action, message, status);
}

QByteArray cookie_value(const QByteArray& jar, const QByteArray& name) { return tiktok_cookie_value(jar, name); }

struct DispatchEntry { TikTokDispatchMaps maps; qint64 expires = 0; QByteArray etag, abtest; };
struct RegionEntry { QString priority, store; qint64 expires = 0; };
std::mutex routing_mutex;
QHash<QByteArray, DispatchEntry> dispatch_cache;
QHash<QByteArray, RegionEntry> region_cache;

TikTokDispatchMaps discover_domains(const TikTokStudioAccountCredentials& account)
{
    const auto key = tiktok_routing_cache_key(account);
    const auto now = QDateTime::currentSecsSinceEpoch();
    {
        std::lock_guard lock(routing_mutex);
        const auto found = dispatch_cache.constFind(key);
        if (found != dispatch_cache.cend() && found->expires > now) return found->maps;
    }
    const bool ios = account.mobile && mobile_is_ios(account.device_profile);
    // iOS's C++ TNC client writes its query raw.
    // iOS: then the attempt's source (1 at startup, 3 for its polling timer) and delay 0.
    static QSet<QByteArray> tnc_started;
    QByteArray suffix;
    if (ios) {
        std::lock_guard lock(routing_mutex);
        suffix = tnc_started.contains(key) ? "&tnc_src=3&delay=0" : "&tnc_src=1&delay=0";
        tnc_started.insert(key);
    }
    const auto query = ios ? ios_query(tiktok_dispatch_params(account)) + suffix : encode_params(tiktok_dispatch_params(account));
    const auto agent = account.mobile ? mobile_user_agent(account.device_profile) : studio_user_agent(account.live_studio_version);
    Headers headers{{"Accept", "application/json"}};
    if (ios) {
        // AWENetworkSetUp's TNC headers: x-tt-token when one is held, sdk-version 2; TTNet adds no Accept.
        headers = {{"Accept", ""}};
        const QByteArray held = tiktok_passport_token(account.device_id, tiktok_cookie_value(account.cookie_jar, "sessionid"));
        if (!held.isEmpty()) headers.push_back({"x-tt-token", held});
        headers.push_back({"sdk-version", "2"});
    }
    const auto routing_cookies = tiktok_dispatch_cookie_header(account);
    if (!routing_cookies.isEmpty()) headers.push_back({"Cookie", routing_cookies});
    CurlSession discovery;
    TikTokDispatchMaps maps;
    QByteArray etag, abtest;
    bool answered = false;
    for (const auto& endpoint : tiktok_dispatch_endpoints(account)) {
        if (tiktok_cancel_requested()) return {};
        const auto response = discovery.request("GET", request_url(endpoint, query), headers, {}, agent, 12000);
        if (!response.error.isEmpty() || response.status < 200 || response.status >= 300) continue;
        const QJsonObject reply = QJsonDocument::fromJson(response.body).object();
        maps = tiktok_dispatch_maps(reply);
        // A mobile app takes TNC's answer with or without dispatch rules (iOS's has none).
        answered = !maps.isEmpty() || (account.mobile && !reply.isEmpty());
        if (answered) { etag = response.ss_etag; abtest = response.tnc_abtest; break; }
    }
    {
        std::lock_guard lock(routing_mutex);
        if (dispatch_cache.size() >= 128) dispatch_cache.clear();
        // Cache a failed discovery briefly so each fallback/heartbeat does not
        // immediately repeat all three requests. Successful routes live 5 min.
        dispatch_cache.insert(key, {maps, now + (answered ? 300 : 30), etag, abtest});
    }
    return maps;
}
QStringList api_hosts(const TikTokStudioAccountCredentials& account)
{
    const auto maps = tiktok_authenticated_host(account, true).isEmpty() ? discover_domains(account) : TikTokDispatchMaps{};
    return tiktok_host_candidates(account, true, maps);
}
QStringList webcast_hosts(const TikTokStudioAccountCredentials& account, bool include_dns_fallbacks = false)
{
    if (!include_dns_fallbacks && !account.live_webcast_host.isEmpty()) return {account.live_webcast_host};
    const bool discover = !account.mobile || include_dns_fallbacks || tiktok_authenticated_host(account, false).isEmpty();
    const auto maps = discover ? discover_domains(account) : TikTokDispatchMaps{};
    return tiktok_host_candidates(account, false, maps, include_dns_fallbacks);
}
constexpr auto passport_app_key = "884c28a44b61b78f9d837fc8b0967178";

Params passport_signed(Params params, const Params &body = {})
{
	QStringList keys;
	for (const auto &[key, value] : params) {
		if (!value.isNull() && key != QStringLiteral("sign") && key != QStringLiteral("qs") &&
			key != QStringLiteral("isResend") && key != QStringLiteral("next") &&
			key != QStringLiteral("baseURL") && key != QStringLiteral("extra_params"))
			keys.push_back(key);
	}
	keys.removeDuplicates();
	std::sort(keys.begin(), keys.end());
	if (keys.size() > 10)
		keys = keys.mid(0, 10);
	auto value_for = [](const Params &items, const QString &key) {
		for (const auto &item : items)
			if (item.first == key)
				return item.second;
		return QString{};
	};
	QStringList param_parts;
	for (const QString &key : keys)
		param_parts << key + QLatin1Char('=') + value_for(params, key);
	QStringList body_keys;
	for (const auto &[key, value] : body)
		if (!value.isNull())
			body_keys << key;
	body_keys.removeDuplicates();
	std::sort(body_keys.begin(), body_keys.end());
	QStringList body_parts;
	for (const QString &key : body_keys)
		body_parts << key + QLatin1Char('=') + value_for(body, key);
	const QByteArray base = (param_parts.join(QLatin1Char('&')) + QLatin1Char('&') +
		body_parts.join(QLatin1Char('&')) + QStringLiteral("&app_key=") +
		QString::fromLatin1(passport_app_key)).toUtf8();
	const QString sign = QString::fromLatin1(QCryptographicHash::hash(base, QCryptographicHash::Md5).toHex());
	const QByteArray joined = keys.join(QLatin1Char(',')).toUtf8();
	QByteArray qs;
	qs.reserve(joined.size() * 2);
	for (const char byte : joined)
		qs += QByteArray::number(static_cast<uint8_t>(byte) ^ 5, 16).rightJustified(2, '0');
	params.push_back({QStringLiteral("sign"), sign});
	params.push_back({QStringLiteral("qs"), QString::fromLatin1(qs)});
	return params;
}

QString StudioWebcastSdkVersion(const QString& version)
{
    return normalized_version(version).remove(QLatin1Char('.'));
}

Params studio_params(const TikTokStudioAccountCredentials &account)
{
	const auto priority = !account.priority_region.isEmpty() ? account.priority_region : account.mobile
        ? tiktok_country_code(account.device_profile.value("request_params").toObject().value("priority_region").toString()) : QString();
	if (account.mobile)
		return mobile_request_params(account, priority);
	const auto version = normalized_version(account.live_studio_version);
	const QString locale = studio_locale();
	const QString language = QLocale::system().name().section(QLatin1Char('_'), 0, 0).toLower();
	const QString timezone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
	Params params{{QStringLiteral("aid"), QStringLiteral("8311")},
		{QStringLiteral("app_name"), QStringLiteral("tiktok_live_studio")},
		{QStringLiteral("device_id"), account.device_id.isEmpty() ? QStringLiteral("0") : account.device_id},
		{QStringLiteral("install_id"), account.install_id.isEmpty() ? QStringLiteral("0") : account.install_id},
		{QStringLiteral("channel"), QStringLiteral("studio")},
		{QStringLiteral("version_code"), version},
		{QStringLiteral("device_platform"), QStringLiteral("windows")},
		{QStringLiteral("timezone_name"), timezone},
		{QStringLiteral("screen_width"), QStringLiteral("1920")},
		{QStringLiteral("screen_height"), QStringLiteral("1080")},
		{QStringLiteral("browser_language"), locale},
		{QStringLiteral("browser_platform"), QStringLiteral("Win32")},
		{QStringLiteral("browser_name"), QStringLiteral("Mozilla")},
		{QStringLiteral("browser_version"), studio_browser_version(account.live_studio_version)},
		{QStringLiteral("language"), language},
		{QStringLiteral("app_language"), language},
		{QStringLiteral("webcast_language"), language},
		{QStringLiteral("priority_region"), priority},
		{QStringLiteral("webcast_sdk_version"), StudioWebcastSdkVersion(version)}, {QStringLiteral("live_mode"), QStringLiteral("6")}};
	// LIVE Studio leaves the region out until it knows it.
	if (priority.isEmpty())
		params.removeIf([](const auto &param) { return param.first == QStringLiteral("priority_region"); });
	return params;
}

struct SignedRequestResult {
	QJsonObject object;
	QByteArray binary;
	QByteArray device_guard_server_data;
	QString error;
    bool retryable = false;
    bool transient = false;
    bool dns_failure = false;
};

// TikTok 48.2.4's security SDK fetches a seed (/ms/get_seed) and a token
// (/sdi/get_token) when the app starts; every later signature carries them
// with the session's start time and request counter. The signing API prepares
// and opens these exchanges; the plugin sends them and keeps the state for the
// OBS session, like one run of the app. device_state holds the values the SDK
// reports for the device (memory, storage, battery, boot time, home network,
// install values): the signer returns it with every exchange and the device keeps it.
struct MobileSdkSession {
	qint64 started = 0;
	qint64 attempted = 0;
	int index = 0;
	QString seed, token, report;
	QJsonValue status;
	QJsonObject device_state;
	bool ready = false;
};
std::mutex mobile_sdk_mutex;
QHash<QString, MobileSdkSession> mobile_sdk_sessions;

// A device's session starts from what the last OBS session kept (caller holds mobile_sdk_mutex).
MobileSdkSession &mobile_sdk_session(const QString &device_id)
{
	auto it = mobile_sdk_sessions.find(device_id);
	if (it == mobile_sdk_sessions.end()) {
		const QJsonObject saved = tiktok_saved_sdk_session(device_id);
		MobileSdkSession session;
		session.seed = saved.value("seed").toString();
		session.status = saved.value("seed_status");
		session.token = saved.value("token").toString();
		session.report = saved.value("report_value").toString();
		session.device_state = saved.value("device_state").toObject();
		it = mobile_sdk_sessions.insert(device_id, session);
	}
	return *it;
}

// Caller holds mobile_sdk_mutex.
void save_mobile_sdk_session(const QString &device_id, const MobileSdkSession &session)
{
	QJsonObject entry{{"seed", session.seed}, {"seed_status", session.status}, {"token", session.token},
		{"report_value", session.report}};
	if (!session.device_state.isEmpty())
		entry.insert("device_state", session.device_state);
	tiktok_save_sdk_session(device_id, entry);
}

bool mobile_sdk_applies(const TikTokStudioAccountCredentials &account)
{
	return account.mobile && !mobile_is_ios(account.device_profile) && !account.device_id.isEmpty() &&
		!account.install_id.isEmpty();
}

// The next request's sdk_state. Without an established session the API's
// synthetic state stays in use, so signers without session support keep working.
QJsonObject mobile_sdk_state(const QString &device_id, bool require_session)
{
	std::lock_guard lock(mobile_sdk_mutex);
	auto &session = mobile_sdk_session(device_id);
	if (require_session && session.seed.isEmpty() && session.token.isEmpty())
		return {};
	if (!session.started)
		session.started = QDateTime::currentSecsSinceEpoch();
	QJsonObject state{{"session_start", session.started}, {"request_index", ++session.index}};
	if (!session.seed.isEmpty()) {
		state.insert("seed", session.seed);
		state.insert("seed_status", session.status);
	}
	if (!session.token.isEmpty())
		state.insert("token", session.token);
	if (!session.report.isEmpty())
		state.insert("report_value", session.report);
	return state;
}

QJsonObject mobile_sdk_exchange(CurlSession &session, const TikTokStudioAccountCredentials &account,
	const QString &exchange, const QString &token)
{
	HostedSigningServiceConfig service;
	service.base_url = HostedSigningServiceConfig::resolve_url(account.signer_api_url);
	service.api_key = account.rapidapi_key;
	service.api_key_header = account.signer_api_key_header;
	const QJsonObject profile = mobile_profile_defaults(account.device_profile);
	// Only the profile fields the signer reads to build the exchange leave the PC.
	QJsonObject device;
	for (const auto key : {"aid", "app_version", "version_code", "identifiers", "fingerprint", "apk_first_install_time"})
		if (profile.contains(key)) device.insert(key, profile.value(key));
	device.insert("device_id", account.device_id);
	device.insert("install_id", account.install_id);
	TikTokRequestSignatureInput input;
	input.mobile = true;
	input.aid = QStringLiteral("1233");
	input.device_id = account.device_id;
	input.install_id = account.install_id;
	input.timestamp_seconds = QDateTime::currentSecsSinceEpoch();
	input.headers = {{"user-agent", QString::fromUtf8(mobile_user_agent(profile))}};
	input.sdk_context = mobile_header_context(profile);
	const QJsonObject state = mobile_sdk_state(account.device_id, false);
	input.sdk_context.insert("sdk_state", state);
	QJsonObject request{{"exchange", exchange}, {"device", device}};
	if (exchange == QStringLiteral("get_token") || exchange == QStringLiteral("ri_report"))
		request.insert("token", token);
	if (exchange == QStringLiteral("ri_report"))
		request.insert("session", QJsonObject{{"session_start", state.value("session_start")},
			{"request_index", state.value("request_index")}});
	{
		std::lock_guard lock(mobile_sdk_mutex);
		const QJsonObject saved_state = mobile_sdk_session(account.device_id).device_state;
		if (!saved_state.isEmpty())
			request.insert("device_state", saved_state);
	}
	input.sdk_exchange = request;
	const auto prepared = RapidApiRequestSigner::fetch(service, input);
	if (!prepared.valid())
		return {};
	const QJsonObject root = prepared.response;
	if (root.value("device_state").isObject()) {
		// The values this exchange reports; the device keeps them from now on.
		std::lock_guard lock(mobile_sdk_mutex);
		auto &saved = mobile_sdk_session(account.device_id);
		saved.device_state = root.value("device_state").toObject();
		save_mobile_sdk_session(account.device_id, saved);
	}
	const QByteArray url = root.value("url").toString().toUtf8();
	const QByteArray body = QByteArray::fromBase64(root.value("body_base64").toString().toLatin1());
	Headers headers;
	const QJsonObject signed_headers = root.value("headers").toObject();
	for (auto it = signed_headers.begin(); it != signed_headers.end(); ++it)
		headers.append({it.key().toUtf8(), it.value().toString().toUtf8()});
	const HttpResult response = session.request("POST", url, headers, body, mobile_user_agent(profile), 15000);
	if (!response.error.isEmpty() || response.status != 200 || response.body.isEmpty())
		return {};
	request.remove("token");
	request.remove("session");
	request.remove("device_state");
	request.insert("response_base64", QString::fromLatin1(response.body.toBase64()));
	input.sdk_exchange = request;
	const auto parsed = RapidApiRequestSigner::fetch(service, input);
	return parsed.error.isEmpty() ? parsed.response : QJsonObject{};
}

void ensure_mobile_sdk_session(CurlSession &session, const TikTokStudioAccountCredentials &account)
{
	if (!mobile_sdk_applies(account))
		return;
	const qint64 now = QDateTime::currentSecsSinceEpoch();
	QString token;
	{
		std::lock_guard lock(mobile_sdk_mutex);
		auto &state = mobile_sdk_session(account.device_id);
		// One attempt per quarter hour: a signer without session support keeps the old behavior.
		if (state.ready || (state.attempted && now - state.attempted < 15 * 60))
			return;
		state.attempted = now;
		token = state.token;
	}
	const QJsonObject seed = mobile_sdk_exchange(session, account, QStringLiteral("get_seed"), {});
	if (seed.value("seed").toString().isEmpty())
		return;
	{
		std::lock_guard lock(mobile_sdk_mutex);
		auto &state = mobile_sdk_session(account.device_id);
		state.seed = seed.value("seed").toString();
		state.status = seed.value("seed_status");
		save_mobile_sdk_session(account.device_id, state);
	}
	// Like the app (get_seed, /ri/report, get_token), report with the previous token first.
	// The report earns the per-device value TikTok expects in Argus field 32.
	const QJsonObject report = mobile_sdk_exchange(session, account, QStringLiteral("ri_report"), token);
	if (!report.value("report_value").toString().isEmpty()) {
		std::lock_guard lock(mobile_sdk_mutex);
		auto &state = mobile_sdk_session(account.device_id);
		state.report = report.value("report_value").toString();
		save_mobile_sdk_session(account.device_id, state);
	}
	const QJsonObject issued = mobile_sdk_exchange(session, account, QStringLiteral("get_token"), token);
	std::lock_guard lock(mobile_sdk_mutex);
	auto &state = mobile_sdk_session(account.device_id);
	if (!issued.value("token").toString().isEmpty())
		state.token = issued.value("token").toString();
	state.ready = true;
	save_mobile_sdk_session(account.device_id, state);
}

// LIVE Studio's request headers depend on which part of the app makes the request.
enum class StudioRequest {
	App,       // the app's own HTTP client, through TikTok's network library (TTNet)
	Chat,      // the chat SDK's plain XMLHttpRequest, also through TTNet
	Account,   // the login check on www.tiktok.com, through Chromium
	LoginPage, // the QR login web page
};

StudioRequest studio_request_kind(const QString &url)
{
	const QUrl parsed(url);
	if (parsed.host() == QStringLiteral("www.tiktok.com")) return StudioRequest::Account;
	if (parsed.path().startsWith(QStringLiteral("/passport/web/"))) return StudioRequest::LoginPage;
	if (parsed.path() == QStringLiteral("/webcast/im/fetch/")) return StudioRequest::Chat;
	return StudioRequest::App;
}

// JavaScript's performance.now(): milliseconds since the app started.
QByteArray studio_clock()
{
	static const QElapsedTimer started = [] { QElapsedTimer timer; timer.start(); return timer; }();
	QByteArray value = QByteArray::number(static_cast<double>(started.nsecsElapsed()) / 1e6 + 1000.0, 'f', 1);
	if (value.endsWith(".0")) value.chop(2);
	return value;
}

// TTNet's trace ID: time (ms, low 32 bits), "10", device ID, one varying byte and app ID in hex,
// then the first half again. The same on Windows (8311) and Android (1233).
QByteArray studio_trace_id(const QString &device_id, int aid = 8311)
{
	bool valid = false;
	const qulonglong device = device_id.toULongLong(&valid);
	if (!valid || !device) return {};
	const auto hex = [](qulonglong value, int width) { return QByteArray::number(value, 16).rightJustified(width, '0'); };
	const QByteArray trace = hex(static_cast<quint32>(QDateTime::currentMSecsSinceEpoch()), 8) + "10" + hex(device, 16) +
		hex(QRandomGenerator::global()->bounded(256), 2) + hex(aid, 4);
	return "00-" + trace + '-' + trace.left(16) + "-01";
}

Headers studio_headers(StudioRequest kind, const QByteArray &method, const QByteArray &content_type,
	const TikTokStudioAccountCredentials &account)
{
	if (kind == StudioRequest::LoginPage) {
		Headers headers = login_page_headers();
		headers += Headers{{"Content-Type", content_type}, {"Pragma", "no-cache"}, {"Cache-Control", "no-cache"}};
		return headers;
	}
	Headers headers{{"Accept", kind == StudioRequest::Chat ? "*/*" : "application/json, text/plain, */*"},
		{"Accept-Encoding", "gzip, deflate"}};
	// The HTTP client drops Content-Type from a request without a body; the chat SDK sets it on its GET.
	if (method == "POST" || kind == StudioRequest::Chat)
		headers.push_back({"Content-Type", content_type});
	if (kind != StudioRequest::Chat)
		headers += Headers{{"sdk_aid", "8311"}, {"webcast-ntp-t0", studio_clock()}};
	if (kind == StudioRequest::Account) {
		headers += Headers{{"Accept-Language", studio_locale().toUtf8()}, {"Sec-Fetch-Dest", "empty"},
			{"Sec-Fetch-Mode", "no-cors"}, {"Sec-Fetch-Site", "none"}, {"Priority", "u=4, i"}};
		return headers;
	}
	headers += Headers{{"Sec-CH-UA", "\"Not_A Brand\";v=\"99\", \"Chromium\";v=\"142\""}, {"Sec-CH-UA-Mobile", "?0"},
		{"Sec-CH-UA-Platform", "\"Windows\""}, {"X-SS-DP", "8311"}};
	if (const QByteArray source = cookie_value(account.cookie_jar, "store-country-code-src"); !source.isEmpty())
		headers.push_back({"X-TT-Store-Region-Src", source});
	if (const QByteArray trace = studio_trace_id(account.device_id); !trace.isEmpty())
		headers.push_back({"X-TT-Trace-Id", trace});
	return headers;
}

// x-tt-pba-encode: the app's PNS privacy flags as 4 hex digits: logged in (bits 15-14), guest mode (13-12),
// no consent (11-10), time in the background (9-7, 0 in the foreground), personalized-ads state (6-5).
// TikTok 48.3.3 in the foreground, logged in, sends 4040 on API, Gecko, CDN and socket requests.
constexpr auto android_pba_encode = "4040";

// What TikTok 48.2.4's network stack (TTNet) sends with a foreground app request, in its order, read
// from the app's own request header lists. libcurl places the Cookie header itself. The app's PNS
// region headers carry the phone's location, so they are not sent. passport: TokenFactory's headers
// (passport_token.hpp) in their place. This libcurl cannot decode the app's "br"; CurlSession does that.
// The dsign sign-up as TikTok 48.3.3 sends it (captured): its own headers ahead of TTNet's common ones.
const QByteArrayList dsign_header_lead{"x-tt-request-tag", "tt-ticket-guard-public-key", "x-bd-kmsv", "X-SS-REQ-TICKET",
	"tt-device-guard-iteration-version", "x-tt-pba-encode", "sdk-version", "X-Tt-Token", "passport-sdk-version",
	"oec-cs-si-a", "oec-cs-sdk-version", "oec-vc-sdk-version", "x-vc-bdturing-sdk-version", "Content-Type", "X-SS-STUB",
	"x-bd-content-encoding"};

// content_encoding: TTNet's x-bd-content-encoding for a body it compressed (after X-SS-STUB). lead: names
// that come first, in that order (libcurl still puts its Cookie header first).
Headers android_request_headers(const TikTokStudioAccountCredentials &account, const QByteArray &content_type,
	const QByteArray &body_stub, const Headers &extra_headers, const TikTokRequestSignatureHeaders &signatures,
	const TikTokPassportHeaders &passport, const QByteArray &content_encoding = {}, const QByteArrayList &lead = {})
{
	const QJsonObject release = tiktok_android_release();
	const auto version = [&](const char *key) { return release.value(key).toString().toUtf8(); };
	Headers headers{{"x-bd-kmsv", "0"}, {"X-SS-REQ-TICKET", QByteArray::number(QDateTime::currentMSecsSinceEpoch())},
		{"x-tt-pba-encode", android_pba_encode}};
	headers += passport;
	headers += Headers{{"oec-cs-si-a", "2"},
		{"oec-cs-sdk-version", version("oec_cs_sdk_version")}, {"oec-vc-sdk-version", version("oec_vc_sdk_version")},
		{"x-vc-bdturing-sdk-version", version("bdturing_sdk_version")},
		{"x-tt-request-tag", "n=0;nr=011;bg=0;rs=112;s=-1;p=0"}};
	qsizetype at = headers.size();   // a request's own unknown headers follow x-tt-request-tag
	if (!content_type.isEmpty()) {
		headers.push_back({"Content-Type", content_type});
		if (!body_stub.isEmpty())
			headers.push_back({"X-SS-STUB", body_stub.toUpper()});   // the app writes the body's MD5 in capitals
		if (!content_encoding.isEmpty())
			headers.push_back({"x-bd-content-encoding", content_encoding});
	}
	const QString region = account.store_region.isEmpty() ? tiktok_country_code(QString::fromUtf8(cookie_value(account.cookie_jar, "store-country-code"))) : account.store_region;
	if (!region.isEmpty()) {
		headers.push_back({"x-tt-store-region", region.toUtf8()});
		if (const QByteArray source = cookie_value(account.cookie_jar, "store-country-code-src"); !source.isEmpty())
			headers.push_back({"x-tt-store-region-src", source});
	}
	headers += Headers{{"rpc-persist-pyxis-policy-v-tnc", "1"}, {"X-SS-DP", "1233"}};
	if (const QByteArray trace = studio_trace_id(account.device_id, 1233); !trace.isEmpty())
		headers.push_back({"x-tt-trace-id", trace});
	headers += Headers{{"User-Agent", mobile_user_agent(account.device_profile)}, {"Accept-Encoding", "gzip, deflate, br"},
		{"X-Argus", signatures.x_argus}, {"X-Gorgon", signatures.x_gorgon}, {"X-Khronos", signatures.x_khronos},
		{"X-Ladon", signatures.x_ladon},
		{"Accept", ""}};   // no value: libcurl leaves out its own "Accept: */*"
	// A request's own headers keep the app's place for a known name, else follow x-tt-request-tag.
	for (const auto &[name, value] : extra_headers) {
		const auto known = std::find_if(headers.begin(), headers.end(),
			[&](const auto &header) { return header.first.compare(name, Qt::CaseInsensitive) == 0; });
		if (known != headers.end()) known->second = value;
		else headers.insert(at++, {name, value});
	}
	if (!lead.isEmpty()) {
		Headers first;
		for (const auto &name : lead)
			for (const auto &header : headers)
				if (header.first == name) first.push_back(header);
		for (const auto &header : headers)
			if (!lead.contains(header.first)) first.push_back(header);
		headers = first;
	}
	return headers;
}

// gzip as Java's GZIPOutputStream writes it (no name, time 0, OS 0): TTNet's request-body compression.
QByteArray java_gzip(const QByteArray &raw)
{
	z_stream stream{};
	if (deflateInit2(&stream, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return {};
	QByteArray out(int(deflateBound(&stream, uLong(raw.size()))) + 32, '\0');
	stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(raw.constData()));
	stream.avail_in = uInt(raw.size());
	stream.next_out = reinterpret_cast<Bytef *>(out.data());
	stream.avail_out = uInt(out.size());
	const int status = deflate(&stream, Z_FINISH);
	out.resize(int(stream.total_out));
	deflateEnd(&stream);
	if (status != Z_STREAM_END || out.size() < 10) return {};
	out[9] = '\0';
	return out;
}

void activate_android_device(CurlSession &session, TikTokStudioAccountCredentials &account);
// The token beat when one is due, prepared to be signed together with the request it goes out before (one
// signing call for both, so the beat costs the user no extra API request).
struct PreparedBeat {
	TikTokRequestSignatureInput input;
	QString url;
	QByteArray query, session_id;
};
std::optional<PreparedBeat> prepare_beat(TikTokStudioAccountCredentials &account);
void send_beat(CurlSession &session, TikTokStudioAccountCredentials &account, const PreparedBeat &beat,
	const TikTokRequestSignatureHeaders &signatures);
void device_guard_signup(CurlSession &session, TikTokStudioAccountCredentials &account);
void ios_device_guard_signup(CurlSession &session, TikTokStudioAccountCredentials &account, bool force = false);
void activate_ios_device(CurlSession &session, TikTokStudioAccountCredentials &account);
QByteArray ios_form(Params fields);
// An iOS request's headers: TTNet's User-Agent (its serializer's only own header), the Content-Type with a
// body, the caller's, the iOS SDKs' token and guard headers, the signatures, then TTNet core's x-tt-trace-id.
Headers ios_request_headers(const TikTokStudioAccountCredentials &account, const QByteArray &content_type,
	const QByteArray &stub, const Headers &extra, const TikTokRequestSignatureHeaders &signatures,
	const TikTokPassportHeaders &passport);
// The account's region as the iOS app holds it (op_region, account_region, residence, current_region).
QString ios_account_region(const TikTokStudioAccountCredentials &account)
{
	return account.store_region.isEmpty()
		? tiktok_country_code(QString::fromUtf8(cookie_value(account.cookie_jar, "store-country-code"))) : account.store_region;
}
thread_local bool in_device_signup = false;
// A request with only its own query (TikTok iOS's TTInstall requests: needCommonParams NO).
thread_local bool ios_own_query_only = false;

// Added by the LIVE module's own network stack (ResponseInterceptorV2) to its webcast requests only; the
// account SDK's /passport/ requests and Gecko's go out without them.
bool android_webcast_only(const QString &name)
{
	return name == "webcast_sdk_version" || name == "webcast_language" || name == "webcast_locale" ||
		name == "effect_sdk_version" || name == "current_network_quality_info";
}

SignedRequestResult signed_request(CurlSession &session, TikTokStudioAccountCredentials &account,
	const QByteArray &method, const QString &url, const Params &params, const QByteArray &body = {},
	const QByteArray &content_type = "application/x-www-form-urlencoded; charset=UTF-8",
	const Headers &extra_headers = {}, long timeout_ms = 20000, bool expect_binary = false, bool compress = false)
{
	SignedRequestResult result;
	if (tiktok_cancel_requested()) { result.error = "TikTok request cancelled."; return result; }
	const StudioRequest kind = studio_request_kind(url);
	const bool axios = !account.mobile && (kind == StudioRequest::App || kind == StudioRequest::Account);
	const bool android = account.mobile && !mobile_is_ios(account.device_profile);
	const bool ios = account.mobile && !android;
	if (ios) {
		// The install ID of the device's latest registration, then the launch requests (whose registration can
		// issue a new one) before this request's query is composed.
		const QString latest = tiktok_passport_ios_install_id(account.device_id);
		if (!latest.isEmpty() && latest != account.install_id) {
			account.install_id = latest;
			account.device_profile["install_id"] = latest;
		}
		if (!in_device_signup) activate_ios_device(session, account);
	}
	Params own = params;
	if (android && !QUrl(url).path().startsWith(QLatin1String("/webcast/")))
		own.removeIf([](const auto &param) { return android_webcast_only(param.first); });
	if (ios && ios_own_query_only) {
		own.clear();
	} else if (ios) {
		// iOS: its common parameters (the LIVE SDK's set on /webcast/), then the request's own, without the
		// desktop or Android ones callers carry.
		Params composed = ios_common_params(account, ios_account_region(account), QUrl(url).path().startsWith(QLatin1String("/webcast/")));
		for (const auto &param : own)
			if (!ios_foreign_param(param.first) && std::none_of(composed.begin(), composed.end(),
					[&](const auto &entry) { return entry.first == param.first; }))
				composed.append(param);
		own = composed;
	}
	const QByteArray query = axios ? axios_query(own) : android ? android_query(android_param_order(own))
		: ios ? ios_query(own) : encode_params(own);
	TikTokRequestSignatureInput input;
	input.timestamp_seconds = QDateTime::currentSecsSinceEpoch();
	input.device_id = account.device_id;
	input.mobile = account.mobile;
	input.mobile_implementation = account.mobile && mobile_is_ios(account.device_profile) ? "ios" : "mobile";
	std::optional<PreparedBeat> beat;
	if (account.mobile) {
		ensure_mobile_sdk_session(session, account);
		if (android) {
			activate_android_device(session, account);
			if (!in_device_signup) {
				device_guard_signup(session, account);
				beat = prepare_beat(account);   // takes its SDK request index before this request's
			}
		} else if (!in_device_signup) {
			ios_device_guard_signup(session, account);
			beat = prepare_beat(account);
		}
		input.sdk_context = mobile_header_context(account.device_profile);
		if (mobile_sdk_applies(account)) {
			const QJsonObject state = mobile_sdk_state(account.device_id, true);
			if (!state.isEmpty()) input.sdk_context.insert("sdk_state", state);
		}
	}
	input.aid = account.mobile ? "1233" : "8311";
	input.install_id = account.install_id;
	if (!account.mobile) input.app_version = normalized_version(account.live_studio_version);
	input.url = QString::fromUtf8(request_url(url, query));
	input.body = body;
	if (android) {
		input.headers = {{"user-agent", QString::fromUtf8(mobile_user_agent(account.device_profile))}};
		if (method == "POST" || !body.isEmpty())
			input.headers.insert("content-type", QString::fromUtf8(content_type));
	} else if (account.mobile) {
		input.headers = {{"user-agent", QString::fromUtf8(mobile_user_agent(account.device_profile))},
			{"accept-language", "en-US"}};
		if (method == "POST" || !body.isEmpty())
			input.headers.insert("content-type", QString::fromUtf8(content_type));
	}
	input.encoded_query = query;
	if (!body.isEmpty())
		input.body_stub = QCryptographicHash::hash(body, QCryptographicHash::Md5).toHex();
	HostedSigningServiceConfig service;
	service.base_url = HostedSigningServiceConfig::resolve_url(account.signer_api_url);
	service.api_key = account.rapidapi_key;
	service.api_key_header = account.signer_api_key_header;
	TikTokRequestSignatureHeaders signatures;
	if (beat) {
		const auto both = RapidApiRequestSigner::fetch_many(service, {beat->input, input});
		signatures = both.value(1);
		if (both.value(0).valid()) send_beat(session, account, *beat, both.value(0));
	} else {
		signatures = RapidApiRequestSigner::fetch(service, input);
	}
	if (signatures.quota.known()) {
		if (signatures.quota.limit >= 0)
			account.rapidapi_quota.limit = signatures.quota.limit;
		if (signatures.quota.remaining >= 0)
			account.rapidapi_quota.remaining = signatures.quota.remaining;
		if (!account.rapidapi_quota.has_calendar_reset())
			account.rapidapi_quota.reset_epoch_seconds = 0;
		if (signatures.quota.has_calendar_reset())
			account.rapidapi_quota.reset_epoch_seconds = signatures.quota.reset_epoch_seconds;
		account.rapidapi_quota.observed_epoch_seconds = signatures.quota.observed_epoch_seconds;
	}
	if (!signatures.valid()) {
		result.error = signatures.error;
		result.transient = signatures.transient;
		return result;
	}
	Headers headers;
	const QByteArray session_id = account.mobile ? cookie_value(account.cookie_jar, "sessionid") : QByteArray();
	if (android) {
		// TTNet sends a Content-Type only with a body.
		headers = android_request_headers(account, method == "POST" || !body.isEmpty() ? content_type : QByteArray(),
			input.body_stub, extra_headers, signatures,
			tiktok_passport_request_headers(account.device_id, session_id, input.url, input.timestamp_seconds),
			compress ? QByteArray("gzip") : QByteArray(),
			QUrl(url).path() == QLatin1String(TikTokDsignPath) ? dsign_header_lead : QByteArrayList{});
	} else if (!account.mobile) {
		headers = studio_headers(kind, method, content_type, account);
	} else {
		// Built after the beat went out, so the request carries the token it brought back.
		headers = ios_request_headers(account, method == "POST" || !body.isEmpty() ? content_type : QByteArray(),
			input.body_stub, extra_headers, signatures,
			tiktok_passport_ios_request_headers(account.device_id, session_id, input.url, input.timestamp_seconds));
	}
	if (!account.mobile) {
		for (const auto& [name, value] : extra_headers) {
			headers.removeIf([&](const auto& header) { return header.first.compare(name, Qt::CaseInsensitive) == 0; });
			headers.push_back({name, value});
		}
		headers.push_back({"X-Khronos", signatures.x_khronos});
		headers.push_back({"X-Ladon", signatures.x_ladon});
		headers.push_back({"X-Argus", signatures.x_argus});
		if (!input.body_stub.isEmpty())
			headers.push_back({"X-SS-Stub", input.body_stub});
		const QString region = account.store_region.isEmpty() ? tiktok_country_code(QString::fromUtf8(cookie_value(account.cookie_jar, "store-country-code"))) : account.store_region;
		if (!region.isEmpty())
			headers.push_back({"X-TT-Store-Region", region.toUtf8()});
	}
	// TTNet's body compression: the stub and signatures cover the body, the wire carries it gzipped.
	HttpResult response = session.request(method, request_url(url, query), headers, compress ? java_gzip(body) : body,
		account.mobile ? mobile_user_agent(account.device_profile) : studio_user_agent(account.live_studio_version), timeout_ms);
    result.dns_failure = response.curl_code == CURLE_COULDNT_RESOLVE_HOST;
	if (account.mobile)
		tiktok_passport_observe(account.device_id, session_id, input.url, response.tt_token, response.device_guard_result, !android);
	result.device_guard_server_data = response.device_guard_server_data;
	if (expect_binary) {
		if (response.error.isEmpty() && response.status == 200)
			result.binary = std::move(response.body);
		else
			result.error = QStringLiteral("TikTok request failed.");
	} else {
		const bool protobuf = std::any_of(extra_headers.begin(), extra_headers.end(), [](const auto &header) {
			return header.first.compare("response-format", Qt::CaseInsensitive) == 0 && header.second == "protobuf"; });
		bool decoded = false;
		if (protobuf && response.error.isEmpty() && response.status >= 200 && response.status < 300 &&
				!response.body.trimmed().startsWith('{')) {
			// The iOS LIVE SDK asks for protobuf; a path on the server's live_disable_pb_list answers JSON.
			result.object = decode_protobuf_status(response.body, &decoded);
			if (!decoded) result.error = QStringLiteral("TikTok returned an invalid protobuf reply.");
		} else {
			result.object = response_object(response, QStringLiteral("TikTok request"), &result.error);
		}
	}
    result.transient = !result.error.isEmpty() &&
        (tiktok_transient_transport_error(response.curl_code) || tiktok_transient_http_status(response.status));
    result.retryable = !result.error.isEmpty() && (!response.error.isEmpty() || response.status == 403 || response.status == 404 || response.status == 421 ||
        response.status == 429 || response.status >= 500 || (result.object.isEmpty() && response.status >= 200 && response.status < 300));
	return result;
}

// Android activations this run, per device ID: when last attempted and whether one succeeded.
struct AndroidActivation {
	qint64 at = 0;
	bool done = false;
};
std::mutex android_activation_mutex;
QHash<QString, AndroidActivation> android_activations;

// Activate the Android installation as TikTok 48.2.4 does at each start (app_alert_check): once a run
// per device, again after 15 minutes at the earliest, like the app's AppLog. It waits for the device's
// security-SDK state so it reports the same boot time and SIM. A failure changes nothing: the
// installation's IDs are already issued.
void activate_android_device(CurlSession &session, TikTokStudioAccountCredentials &account)
{
	if (account.device_id.isEmpty() || account.install_id.isEmpty()) return;
	QJsonObject state;
	{
		std::lock_guard lock(mobile_sdk_mutex);
		state = mobile_sdk_session(account.device_id).device_state;
	}
	if (state.isEmpty()) return;
	bool first = false;
	{
		std::lock_guard lock(android_activation_mutex);
		auto &entry = android_activations[account.device_id];
		const qint64 now = QDateTime::currentSecsSinceEpoch();
		if (entry.at && now - entry.at < 15 * 60) return;
		entry.at = now;
		first = !entry.done;
	}
	QJsonObject profile = account.device_profile;
	profile["device_id"] = account.device_id;
	profile["install_id"] = account.install_id;
	MobileActivationRequest request;
	try {
		request = prepare_mobile_activation(profile, state);
	} catch (const std::exception &) {
		return;
	}
	// AppLog's own request tag: n=1 until the app's first successful activation.
	const auto result = signed_request(session, account, "GET", request.url, request.query, {}, {},
		Headers{{"x-tt-request-tag", first ? "t=0;n=1" : "t=0;n=0"}}, 12000);
	if (result.error.isEmpty() && result.object.value("message").toString() == QStringLiteral("success")) {
		std::lock_guard lock(android_activation_mutex);
		android_activations[account.device_id].done = true;
	}
}

// The device-guard sign-up's JSON text from the signing API (its /data inode numbers and directory times
// are generated per device there, as a PC has no phone file system).
QByteArray mobile_dsign_body(const TikTokStudioAccountCredentials &account)
{
	HostedSigningServiceConfig service;
	service.base_url = HostedSigningServiceConfig::resolve_url(account.signer_api_url);
	service.api_key = account.rapidapi_key;
	service.api_key_header = account.signer_api_key_header;
	const QJsonObject profile = mobile_profile_defaults(account.device_profile);
	QJsonObject device;
	for (const auto key : {"aid", "app_version", "version_code", "identifiers", "fingerprint", "apk_first_install_time"})
		if (profile.contains(key)) device.insert(key, profile.value(key));
	device.insert("device_id", account.device_id);
	device.insert("install_id", account.install_id);
	QJsonObject request{{"exchange", "dsign"}, {"device", device}};
	{
		std::lock_guard lock(mobile_sdk_mutex);
		const QJsonObject saved_state = mobile_sdk_session(account.device_id).device_state;
		if (!saved_state.isEmpty()) request.insert("device_state", saved_state);
	}
	TikTokRequestSignatureInput input;
	input.mobile = true;
	input.aid = QStringLiteral("1233");
	input.device_id = account.device_id;
	input.install_id = account.install_id;
	input.timestamp_seconds = QDateTime::currentSecsSinceEpoch();
	input.sdk_exchange = request;
	const auto prepared = RapidApiRequestSigner::fetch(service, input);
	const QString body = prepared.error.isEmpty() ? prepared.response.value("body").toString() : QString();
	return body.startsWith(QLatin1Char('{')) ? body.toUtf8() : QByteArray();
}

// The app's device-guard sign-up (passport_token.hpp), once per device, before its passport requests.
void device_guard_signup(CurlSession &session, TikTokStudioAccountCredentials &account)
{
	if (account.device_id.isEmpty() || account.install_id.isEmpty() || !tiktok_passport_dsign_due(account.device_id)) return;
	const QByteArray body = mobile_dsign_body(account);
	if (body.isEmpty()) return;
	Params params{{QStringLiteral("from"), QStringLiteral("normal")}, {QStringLiteral("from_error"), QStringLiteral("normal")}};
	params += studio_params(account);
	const QString host = tiktok_tnc_host(account, QStringLiteral("log-va.tiktokv.com"));
	in_device_signup = true;
	const auto result = signed_request(session, account, "POST", QStringLiteral("https://%1%2").arg(host, QLatin1String(TikTokDsignPath)),
		params, body, "application/json; charset=utf-8",
		Headers{{"x-tt-request-tag", "n=1;nr=011;bg=0;rs=112;t=0;s=-1;p=0"},
			{"tt-ticket-guard-public-key", tiktok_passport_public_key(account.device_id)},
			{"tt-device-guard-iteration-version", "1"}}, 15000, false, true);
	in_device_signup = false;
	if (!result.error.isEmpty() || result.object.value("message").toString() != QStringLiteral("success")) return;
	const QJsonObject issued = QJsonDocument::fromJson(
		QByteArray::fromBase64(result.object.value("tt-device-guard-server-data").toString().toLatin1())).object();
	const QByteArray token = issued.value("device_token").toString().toUtf8(), sign = issued.value("dtoken_sign").toString().toUtf8();
	if (!token.isEmpty() && !sign.isEmpty()) tiktok_passport_store_device_token(account.device_id, token, sign);
}

// The app's token beat (passport_token.hpp): at the start of a run, then every 10 minutes while requests
// go out. A failure only waits for the next one.
void activate_ios_device(CurlSession &session, TikTokStudioAccountCredentials &account)
{
	// What TikTok iOS sends at each launch, once a run per device: TTInstall's device_register (every launch while
	// register_device_limit_enable is off, its default), the device guard's sign-up after it, and the activation
	// (GET app_alert_check with TTInstall's own query).
	static std::mutex mutex;
	static QSet<QString> launched;
	if (account.device_id.isEmpty() || account.install_id.isEmpty() || !tiktok_passport_signups_enabled()) return;
	{
		std::lock_guard lock(mutex);
		if (launched.contains(account.device_id)) return;
		launched.insert(account.device_id);
	}
	in_device_signup = true;
	try {
		const auto request = prepare_mobile_registration(account.device_profile);
		CurlSession registration;
		QString error;
		const auto response = response_object(registration.request("POST", request.url.toEncoded(), request.headers,
			request.body, mobile_user_agent(account.device_profile), 25000), "iOS registration", &error);
		const auto registered = error.isEmpty() ? parse_mobile_registration(response) : QJsonObject{};
		if (registered.value("device_id").toString() == account.device_id && !registered.value("install_id").toString().isEmpty()) {
			// TTInstall keeps the IDs the server returns (a new install ID after a channel change, say).
			if (registered.value("install_id").toString() != account.install_id) {
				account.install_id = registered.value("install_id").toString();
				account.device_profile["install_id"] = account.install_id;
				tiktok_passport_set_ios_install_id(account.device_id, account.install_id);
			}
			in_device_signup = false;
			ios_device_guard_signup(session, account, true);   // TTInstall signs up after each registration
			in_device_signup = true;
		}
	} catch (const std::exception &) {}
	const auto profile = mobile_profile_defaults(account.device_profile);
	const QString version = profile.value("app_version").toString("46.5.0"), channel = QStringLiteral("App Store");
	const QString url = QStringLiteral("https://log-va.tiktokv.com/service/2/app_alert_check/?") +
		QString::fromLatin1(ios_activation_query(profile, tiktok_passport_ios_activated(account.device_id, version, channel)));
	ios_own_query_only = true;
	const auto result = signed_request(session, account, "GET", url, {}, {}, {}, Headers{{"x-tt-request-tag", "t=0;n=0"}}, 12000);
	ios_own_query_only = false;
	in_device_signup = false;
	if (result.error.isEmpty() && result.object.value("message").toString() == QLatin1String("success"))
		tiktok_passport_set_ios_activated(account.device_id, version, channel,
			result.object.value("data").toObject().value("is_activated").toVariant().toInt() != 0);
}

void ios_device_guard_signup(CurlSession &session, TikTokStudioAccountCredentials &account, bool force)
{
	if (account.device_id.isEmpty() || account.install_id.isEmpty() || !tiktok_passport_dsign_due(account.device_id, force)) return;
	IosDsignRequest request;
	try {
		request = prepare_ios_dsign(account.device_profile, tiktok_passport_ios_device_values(account.device_id,
			account.device_profile.value("fingerprint").toObject().value("model").toString()));
	} catch (const std::exception &) {
		return;
	}
	// TTInstallDeviceZTIManager puts tt_data and from into the URL itself; TTNet appends its common parameters after.
	QUrlQuery own;
	for (const auto &[name, value] : request.query) own.addQueryItem(name, value);
	const QString host = tiktok_tnc_host(account, QStringLiteral("log-va.tiktokv.com"));
	const QString url = QStringLiteral("https://%1%2?%3").arg(host, QLatin1String(TikTokDsignPath), own.toString(QUrl::FullyEncoded));
	Headers headers;
	for (const auto &header : request.headers)
		if (header.first.compare("Content-Type", Qt::CaseInsensitive) != 0) headers.push_back(header);
	headers += Headers{{"tt-device-guard-iteration-version", "1"}, {"tt-ticket-guard-public-key", tiktok_passport_public_key(account.device_id)}};
	in_device_signup = true;
	const auto result = signed_request(session, account, "POST", url, studio_params(account), request.body,
		"application/octet-stream;tt-data=a", headers, 15000);
	in_device_signup = false;
	const QJsonObject issued = QJsonDocument::fromJson(QByteArray::fromBase64(result.device_guard_server_data)).object();
	const QByteArray token = issued.value("device_token").toString().toUtf8(), sign = issued.value("dtoken_sign").toString().toUtf8();
	if (!token.isEmpty() && !sign.isEmpty()) tiktok_passport_store_device_token(account.device_id, token, sign);
}

Headers ios_request_headers(const TikTokStudioAccountCredentials &account, const QByteArray &content_type,
	const QByteArray &stub, const Headers &extra, const TikTokRequestSignatureHeaders &signatures,
	const TikTokPassportHeaders &passport)
{
	Headers headers{{"User-Agent", mobile_user_agent(account.device_profile)}, {"Accept-Language", "en-US"}};
	if (!content_type.isEmpty()) headers.push_back({"Content-Type", content_type});
	const auto put = [&headers](const QByteArray &name, const QByteArray &value) {
		headers.removeIf([&](const auto &header) { return header.first.compare(name, Qt::CaseInsensitive) == 0; });
		headers.push_back({name, value});
	};
	for (const auto &[name, value] : extra) put(name, value);
	for (const auto &[name, value] : passport) put(name, value);
	headers += Headers{{"X-Gorgon", signatures.x_gorgon}, {"X-Khronos", signatures.x_khronos}, {"X-Ladon", signatures.x_ladon},
		{"X-Argus", signatures.x_argus}};
	if (!stub.isEmpty()) headers.push_back({"X-SS-Stub", stub});
	if (const QByteArray trace = studio_trace_id(account.device_id, 1233); !trace.isEmpty())
		headers.push_back({"x-tt-trace-id", trace});
	// TTNet's serializer adds no Accept; without a value libcurl leaves out its own "Accept: */*" (a caller's,
	// such as TTInstall's on the sign-up, stays).
	if (std::none_of(headers.begin(), headers.end(), [](const auto &header) { return header.first.compare("Accept", Qt::CaseInsensitive) == 0; }))
		headers.push_back({"Accept", ""});
	return headers;
}

std::optional<PreparedBeat> prepare_beat(TikTokStudioAccountCredentials &account)
{
	PreparedBeat beat;
	beat.session_id = cookie_value(account.cookie_jar, "sessionid");
	if (account.device_id.isEmpty()) return std::nullopt;
	const bool ios = mobile_is_ios(account.device_profile);
	Params params = tiktok_passport_beat_due(account.device_id, beat.session_id, ios);
	if (params.isEmpty()) return std::nullopt;
	params += studio_params(account);
	if (!ios) params.removeIf([](const auto &param) { return android_webcast_only(param.first); });   // an account-SDK request
	beat.url = QStringLiteral("https://%1%2").arg(tiktok_tnc_host(account, QString::fromLatin1(TikTokBeatHost)), QLatin1String(TikTokBeatPath));
	if (ios) {
		// iOS appends the common parameters first, then the beat's own (scene, first_beat).
		Params composed = ios_common_params(account, ios_account_region(account), false);
		for (const auto &param : params)
			if (!ios_foreign_param(param.first) && std::none_of(composed.begin(), composed.end(),
					[&](const auto &entry) { return entry.first == param.first; }))
				composed.append(param);
		params = composed;
	}
	beat.query = ios ? ios_query(params) : android_query(android_param_order(params));
	auto &input = beat.input;
	input.timestamp_seconds = QDateTime::currentSecsSinceEpoch();
	input.device_id = account.device_id;
	input.install_id = account.install_id;
	input.mobile = true;
	input.mobile_implementation = ios ? QStringLiteral("ios") : QStringLiteral("mobile");
	input.aid = QStringLiteral("1233");
	input.sdk_context = mobile_header_context(account.device_profile);
	if (mobile_sdk_applies(account)) {
		const QJsonObject state = mobile_sdk_state(account.device_id, true);
		if (!state.isEmpty()) input.sdk_context.insert("sdk_state", state);
	}
	input.url = QString::fromUtf8(request_url(beat.url, beat.query));
	input.headers = {{"user-agent", QString::fromUtf8(mobile_user_agent(account.device_profile))}};
	if (ios) input.headers.insert("accept-language", "en-US");
	input.encoded_query = beat.query;
	return beat;
}

void send_beat(CurlSession &session, TikTokStudioAccountCredentials &account, const PreparedBeat &beat,
	const TikTokRequestSignatureHeaders &signatures)
{
	const bool ios = mobile_is_ios(account.device_profile);
	const Headers headers = ios
		? ios_request_headers(account, {}, {}, {}, signatures,
			tiktok_passport_ios_request_headers(account.device_id, beat.session_id, beat.input.url, beat.input.timestamp_seconds))
		: android_request_headers(account, {}, {}, {}, signatures,
			tiktok_passport_request_headers(account.device_id, beat.session_id, beat.input.url, beat.input.timestamp_seconds));
	const HttpResult response = session.request("GET", request_url(beat.url, beat.query), headers, {},
		mobile_user_agent(account.device_profile), 12000);
	tiktok_passport_observe(account.device_id, beat.session_id, beat.input.url, response.tt_token, response.device_guard_result, ios);
	QString error;
	const QJsonObject reply = response_object(response, QStringLiteral("TikTok token beat"), &error);
	if (error.isEmpty()) tiktok_passport_beat_done(account.device_id, beat.session_id, reply);
}

void ensure_region_context(CurlSession& session, TikTokStudioAccountCredentials& account)
{
    if (account.region_checked) return;
    account.region_checked = true;
    if (!account.preferred_region.isEmpty()) {
        // Chosen in settings: no region_check request. The store region comes from the login cookie.
        account.priority_region = account.preferred_region;
        if (account.store_region.isEmpty())
            account.store_region = tiktok_country_code(QString::fromUtf8(cookie_value(account.cookie_jar, "store-country-code")));
        return;
    }
    const auto key = tiktok_region_cache_key(account);
    const auto now = QDateTime::currentSecsSinceEpoch();
    {
        std::lock_guard lock(routing_mutex);
        const auto cached = region_cache.constFind(key);
        if (cached != region_cache.cend() && cached->expires > now) {
            account.priority_region = cached->priority;
            if (account.store_region.isEmpty()) account.store_region = cached->store;
            else region_cache[key].store = account.store_region;
            return;
        }
    }
    for (const auto& host : webcast_hosts(account)) {
        if (tiktok_cancel_requested()) return;
        const auto response = signed_request(session, account, "GET", "https://" + host + "/webcast/game/basic/region_check/", studio_params(account), {},
            "application/x-www-form-urlencoded", {}, 12000);
        if (!response.error.isEmpty()) { if (!response.retryable) return; continue; }
        if (!webcast_error(response.object, "TikTok region check").isEmpty()) return;
        const auto data = response.object.value("data").toObject();
        const auto priority = tiktok_country_code(data.value("priority_region").toString());
        if (priority.isEmpty()) continue;
        account.priority_region = priority;
        if (account.store_region.isEmpty()) account.store_region = tiktok_country_code(data.value("store_region").toString());
        if (account.store_region.isEmpty()) account.store_region = tiktok_country_code(QString::fromUtf8(cookie_value(account.cookie_jar, "store-country-code")));
        std::lock_guard lock(routing_mutex);
        if (region_cache.size() >= 128) region_cache.clear();
        region_cache.insert(key, {account.priority_region, account.store_region, now + 20 * 60});
        return;
    }
    // Discovery is optional, as in the original app. Desktop keeps an empty
    // priority; Android can retain the captured profile's priority instead.
}

QString fetch_studio_version(CurlSession &session)
{
    const Params params{{"app", "1"}, {"aid", "8311"}, {"from_aid", "8311"},
        {"device_platform", "win"}, {"from_version", minimum_studio_version}, {"version_code", minimum_studio_version}};
    const HttpResult response = session.request("GET", request_url(
        "https://webcast.tiktokv.com/service/settings/v3/", encode_params(params)),
        {{"Accept", "application/json"}}, {}, studio_user_agent(minimum_studio_version), 5000);
    QString error;
    const auto root = response_object(response, "LIVE Studio version check", &error);
    const auto offer = root.value("data").toObject().value("settings").toObject().value("live_studio_upgrade_windows").toObject();
    const auto version = offer.value("version").toString();
    if (offer.value("enable") != true || !QRegularExpression("^[0-9]+\\.[0-9]+\\.[0-9]+$").match(version).hasMatch())
        return {};
    return normalized_version(version);
}

// The zone's current English name from Windows' ICU, which Electron's Date also uses
// ("Central European Standard Time" where Windows itself says "W. Europe Standard Time").
QString icu_zone_name(const QString &zone_id)
{
#ifdef Q_OS_WIN
	QLibrary icu(QStringLiteral("icu"));
	const auto open = reinterpret_cast<void *(*)(const char16_t *, int32_t, const char *, int, int *)>(
		icu.resolve("ucal_open"));
	const auto close = reinterpret_cast<void (*)(void *)>(icu.resolve("ucal_close"));
	const auto in_daylight = reinterpret_cast<int8_t (*)(const void *, int *)>(icu.resolve("ucal_inDaylightTime"));
	const auto display_name = reinterpret_cast<int32_t (*)(const void *, int, const char *, char16_t *, int32_t, int *)>(
		icu.resolve("ucal_getTimeZoneDisplayName"));
	if (!open || !close || !in_daylight || !display_name) return {};
	int status = 0;
	void *calendar = open(reinterpret_cast<const char16_t *>(zone_id.utf16()), static_cast<int32_t>(zone_id.size()),
		"en_US", 0, &status);
	if (!calendar) return {};
	char16_t name[128]{};
	int32_t length = 0;
	if (status <= 0) {
		// UCalendarDisplayNameType: UCAL_STANDARD = 0, UCAL_DST = 2.
		const int kind = in_daylight(calendar, &status) ? 2 : 0;
		length = display_name(calendar, kind, "en_US", name, 128, &status);
	}
	close(calendar);
	return status <= 0 && length > 0 && length < 128 ? QString::fromUtf16(name, length) : QString();
#else
	Q_UNUSED(zone_id);
	return {};
#endif
}

// LIVE Studio writes a request's own parameters unescaped (pc_uuid keeps a literal "+"; only
// its spaces become %20), then its HTTP client (axios) appends the common ones, with "+" for a space.
QByteArray studio_query(const Params &own, const Params &common)
{
	QByteArray query;
	for (const auto &[name, value] : own)
		query += (query.isEmpty() ? "" : "&") + name.toUtf8() + '=' + QUrl::toPercentEncoding(value, "+:,");
	return query + '&' + axios_query(common);
}

QString register_device(CurlSession &session, TikTokStudioAccountCredentials *account)
{
	refresh_tiktok_studio_version(*account);
	QByteArray mac;
	for (int index = 0; index < 6; ++index) {
		int octet = QRandomGenerator::global()->bounded(256);
		if (index == 0)
			octet = (octet | 0x02) & 0xfe;
		if (!mac.isEmpty())
			mac += ':';
		mac += QByteArray::number(octet, 16).rightJustified(2, '0');
	}
	// Random values in the form LIVE Studio gets from WMIC, lowercased; nothing is read from this
	// PC. System maker and product name as these boards' firmware reports them
	// (linux-hardware.org DMI probes).
	const QString gigabyte = QStringLiteral("gigabyte technology co., ltd.");
	const QString msi = QStringLiteral("micro-star international co., ltd.");
	const QList<QPair<QString, QString>> systems{{gigabyte, "b450 aorus elite"}, {gigabyte, "b450m aorus elite"},
		{gigabyte, "b550 aorus elite v2"}, {msi, "ms-7c56"}, {msi, "ms-7c91"}, {msi, "ms-7c95"}};
	const auto [manufacturer, model] = systems.at(QRandomGenerator::global()->bounded(systems.size()));
	// Windows reports an NVMe disk's EUI-64; 00-25-38 is Samsung's prefix.
	const QString eui = "002538" + random_text(10, "0123456789abcdef");
	const QString pc_serial = eui.mid(0, 4) + '_' + eui.mid(4, 4) + '_' + eui.mid(8, 4) + '_' + eui.mid(12, 4) + '.';
	// Windows releases that include WMIC (10 22H2, 11 22H2 and 23H2). Later ones do not have it.
	const QStringList os_versions{QStringLiteral("10.0.19045"), QStringLiteral("10.0.22621"), QStringLiteral("10.0.22631")};
	const QString os_version = os_versions.at(QRandomGenerator::global()->bounded(os_versions.size()));
	const QString resolution = QStringLiteral("1920x1080"); // as every later request reports
	const QString width = resolution.section(QLatin1Char('x'), 0, 0);
	const QString height = resolution.section(QLatin1Char('x'), 1, 1);
	const QString locale = studio_locale();
	const QString language = QLocale::system().name().section(QLatin1Char('_'), 0, 0).toLower();
	const QString timezone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
	const int timezone_offset = QDateTime::currentDateTime().offsetFromUtc();
	const int offset_minutes = qAbs(timezone_offset) / 60;
	const QString offset_sign = timezone_offset < 0 ? QStringLiteral("-") : QStringLiteral("+");
	const QString offset_hour = QString::number(offset_minutes / 60).rightJustified(2, QLatin1Char('0'));
	const QString offset_minute = QString::number(offset_minutes % 60).rightJustified(2, QLatin1Char('0'));
	const QString timezone_gmt = "GMT" + offset_sign + offset_hour + offset_minute;
	QString timezone_label = icu_zone_name(timezone);
	if (timezone_label.isEmpty()) // ICU's own form for a zone without a name.
		timezone_label = timezone_offset ? "GMT" + offset_sign + offset_hour + ':' + offset_minute : QStringLiteral("GMT");
	const QString pc_uuid = QUuid::createUuid().toString(QUuid::WithoutBraces) + manufacturer + model +
		timezone_gmt + QString::fromLatin1(mac);
	const QJsonObject header{{QStringLiteral("device_id"), 0}, {QStringLiteral("install_id"), 0},
		{QStringLiteral("os"), QStringLiteral("Windows")}, {QStringLiteral("device_platform"), QStringLiteral("windows")},
		{QStringLiteral("sdk_version"), QStringLiteral("1.0.2")}, {QStringLiteral("aid"), QStringLiteral("8311")},
		{QStringLiteral("mc"), QString::fromLatin1(mac)}, {QStringLiteral("channel"), QStringLiteral("studio")},
		{QStringLiteral("package"), QStringLiteral("tiktok_live_studio")},
		{QStringLiteral("language"), locale},
		{QStringLiteral("app_version"), account->live_studio_version},
		{QStringLiteral("os_version"), os_version}, {QStringLiteral("device_model"), model},
		{QStringLiteral("time_zone"), timezone_gmt},
		{QStringLiteral("tz_name"), timezone_label},
		{QStringLiteral("tz_offset"), timezone_offset}, {QStringLiteral("resolution"), resolution},
		{QStringLiteral("app_region"), QString()}, {QStringLiteral("app_language"), QString()},
		{QStringLiteral("display_name"), QStringLiteral("tiktok_live_studio")},
		{QStringLiteral("pc_uuid"), pc_uuid}, {QStringLiteral("pc_serial"), pc_serial}};
	const QJsonObject payload{{QStringLiteral("header"), header}, {QStringLiteral("_gen_time"), 0},
		{QStringLiteral("magic_tag"), QStringLiteral("ss_app_log")}};
	const QByteArray json = QJsonDocument(payload).toJson(QJsonDocument::Compact);
	const QByteArray encrypted = encrypt_tiktok_device_registration_payload(json, QDateTime::currentSecsSinceEpoch());
	if (encrypted.isEmpty())
		return QStringLiteral("The TikTok device-registration payload could not be prepared.");
	const Params common{{"aid", "8311"}, {"app_name", "tiktok_live_studio"}, {"device_id", "0"}, {"install_id", "0"},
		{"channel", "studio"}, {"version_code", account->live_studio_version}, {"device_platform", "windows"},
		{"timezone_name", timezone}, {"screen_width", width}, {"screen_height", height},
		{"browser_language", locale}, {"browser_platform", "Win32"}, {"browser_name", "Mozilla"},
		{"browser_version", studio_browser_version(account->live_studio_version)},
		{"language", language}, {"app_language", language}, {"webcast_language", language},
		{"webcast_sdk_version", StudioWebcastSdkVersion(account->live_studio_version)}, {"live_mode", "6"}};
	const auto log_host = tiktok_resolve_host("log.tiktokv.com", discover_domains(*account));
	const auto post = [&](const char *path, const Params &own, const QByteArray &body) {
		const Headers headers{{"Accept", "application/json, text/plain, */*"}, {"Content-Type", "application/json"},
			{"Accept-Encoding", "gzip, deflate"}, {"User-Agent", "TTNetwork PC"}, {"X-SS-DP", "8311"},
			{"sdk_aid", "8311"}, {"webcast-ntp-t0", studio_clock()},
			{"X-SS-Stub", QCryptographicHash::hash(body, QCryptographicHash::Md5).toHex()}};
		return session.request("POST", request_url(QStringLiteral("https://%1%2").arg(log_host, QLatin1String(path)),
			studio_query(own, common)), headers, body, "TTNetwork PC", 25000);
	};
	const HttpResult response = post("/service/2/desktop/device_register/", {{"aid", "8311"}, {"channel", "studio"},
		{"os", "Windows"}, {"os_version", os_version}, {"device_type", "windows"}, {"device_platform", "windows"},
		{"version_code", account->live_studio_version}, {"pc_uuid", pc_uuid}, {"pc_serial", pc_serial}}, encrypted);
	const QByteArray updated_cookies = session.cookies();
	if (!updated_cookies.isEmpty())
		account->cookie_jar = updated_cookies;
	QString error;
	const QJsonObject root = response_object(response, QStringLiteral("TikTok device registration"), &error);
	if (!error.isEmpty())
		return error;
    error = webcast_error(root, "TikTok device registration");
    if (!error.isEmpty()) return error;
	const QJsonObject source = root.value(QStringLiteral("data")).isObject()
		? root.value(QStringLiteral("data")).toObject() : root;
	const auto issued = [&](const QString &name) {
		const QString text = source.value(name + "_str").toString().trimmed();
		return text.isEmpty() ? source.value(name).toVariant().toString().trimmed() : text;
	};
	account->device_id = issued("device_id");
	account->install_id = issued("install_id");
	if (!account->has_device())
		return QStringLiteral("TikTok device registration did not return device and install identifiers.");
	// LIVE Studio activates the new installation right away. The IDs are already issued,
	// so a failure here does not lose them.
	if (!tiktok_cancel_requested())
		post("/service/2/app_alert_check/", {{"aid", "8311"}, {"app_name", "tiktok_live_studio"}, {"channel", "studio"},
			{"device_id", account->device_id}, {"iid", account->install_id}, {"os", "Windows"},
			{"device_platform", "windows"}, {"version_code", account->live_studio_version},
			{"pc_uuid", pc_uuid}, {"pc_serial", pc_serial}}, "{}");
	account->cookie_jar = session.cookies();
	return {};
}

struct LiveSyncResult {
	TikTokStudioLive live;
	QString error;
};

QString split_stream_url(const QString &push_url, QString *server, QString *key)
{
	const int slash = push_url.lastIndexOf(QLatin1Char('/'));
	if (slash <= push_url.indexOf(QStringLiteral("://")) + 2 || slash >= push_url.size() - 1)
		return QStringLiteral("TikTok returned an invalid RTMP push URL.");
	*server = push_url.left(slash);
	*key = push_url.mid(slash + 1);
	return {};
}

QString room_id_from(const QJsonObject &room)
{
	const QJsonObject living = room.value(QStringLiteral("living_room_attrs")).toObject();
	QString value = living.value(QStringLiteral("room_id_str")).toString();
	if (value.isEmpty()) value = living.value(QStringLiteral("room_id")).toVariant().toString();
	if (value.isEmpty()) value = room.value(QStringLiteral("id_str")).toString();
	if (value.isEmpty()) value = room.value(QStringLiteral("id")).toVariant().toString();
	return value;
}

QString stream_id_from(const QJsonObject &room)
{
	QString value = room.value(QStringLiteral("stream_id_str")).toString();
	if (value.isEmpty()) value = room.value(QStringLiteral("stream_id")).toVariant().toString();
	return value;
}

// The fields in a Java HashMap's iteration order, the order TikTok's Android forms are sent in: it
// depends only on the keys (String.hashCode, the table size), with insertion order within a bucket.
// Checked against the app's own ping form.
Params java_hashmap_order(const Params &fields)
{
	qsizetype size = 16;
	while (fields.size() > size * 3 / 4) size *= 2;
	const auto bucket = [size](const QString &key) {
		quint32 hash = 0;
		for (const QChar c : key) hash = 31 * hash + c.unicode();
		return (hash ^ (hash >> 16)) & quint32(size - 1);
	};
	Params result = fields;
	std::stable_sort(result.begin(), result.end(), [&](const auto &a, const auto &b) { return bucket(a.first) < bucket(b.first); });
	return result;
}

// The app's go-live session ID ("goLiveSession_<uuid>_<ms>_<0..99>"), made at create and sent with every
// anchor ping until the finish. A room resumed in a later run gets a new one.
std::mutex go_live_mutex;
QHash<QString, QString> go_live_sessions;
QSet<QString> stream_status_started;

QString new_go_live_session_id()
{
	return QStringLiteral("goLiveSession_%1_%2_%3").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))
		.arg(QDateTime::currentMSecsSinceEpoch()).arg(QRandomGenerator::global()->bounded(100));
}

QString go_live_session(const QString &room_id)
{
	std::lock_guard lock(go_live_mutex);
	auto &id = go_live_sessions[room_id];
	if (id.isEmpty()) id = new_go_live_session_id();
	return id;
}

bool android_account(const TikTokStudioAccountCredentials &account)
{
	return account.mobile && !mobile_is_ios(account.device_profile);
}

// GET /webcast/room/stream_status/ as the Android app sends it (1 = pushing, 3 = ended).
void stream_status_sync(CurlSession &session, TikTokStudioAccountCredentials *account,
	const QString &room_id, const QString &stream_id, int status)
{
	Params params = studio_params(*account);
	const Params fields{{QStringLiteral("room_id"), room_id}, {QStringLiteral("status"), QString::number(status)},
		{QStringLiteral("stream_id"), stream_id}, {QStringLiteral("timestamp"), QString::number(QDateTime::currentMSecsSinceEpoch())}};
	const QStringList hosts = webcast_hosts(*account);
	if (hosts.isEmpty()) return;
	if (account->mobile && !android_account(*account))
		// TikTok iOS: GBLStreamStateApi's POST form, protobuf reply.
		signed_request(session, *account, "POST", QStringLiteral("https://%1/webcast/room/stream_status/").arg(hosts.front()),
			params, ios_form(fields), "application/x-www-form-urlencoded; charset=UTF-8", Headers{{"response-format", "protobuf"}}, 5000);
	else
		signed_request(session, *account, "GET", QStringLiteral("https://%1/webcast/room/stream_status/").arg(hosts.front()),
			params + fields, {}, {}, {}, 5000);
	const QByteArray updated_cookies = session.cookies();
	if (!updated_cookies.isEmpty())
		account->cookie_jar = updated_cookies;
}

// A TikTok iOS LIVE POST form (HTSLiveApiRequest): its keys sorted, AFNetworking-style percent escaping
// (unreserved characters, '/' and '?' stay).
QByteArray ios_form(Params fields)
{
	std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
	QByteArray body;
	for (const auto &[name, value] : fields) {
		if (!body.isEmpty()) body += '&';
		body += QUrl::toPercentEncoding(name) + '=' + QUrl::toPercentEncoding(value, "/?");
	}
	return body;
}

QString heartbeat_sync(CurlSession &session, TikTokStudioAccountCredentials *account,
	const QString &room_id, const QString &stream_id, int status, bool *room_is_living = nullptr)
{
	if (room_is_living)
		*room_is_living = false;
	Params params = studio_params(*account);
	const bool android = android_account(*account);
	Params data{{QStringLiteral("status"), QString::number(status)},
		{QStringLiteral("room_id"), room_id}, {QStringLiteral("stream_id"), stream_id}};
	if (android)
		// TikTok 48.3.3's own ping form: reason_no 1 = ended by the anchor (the finish's default);
		// bit_rate is 0 without push stats.
		data = java_hashmap_order(Params{{QStringLiteral("room_id"), room_id}, {QStringLiteral("status"), QString::number(status)},
			{QStringLiteral("stream_id"), stream_id}, {QStringLiteral("reason_no"), status == 4 ? QStringLiteral("1") : QStringLiteral("0")},
			{QStringLiteral("bit_rate"), QStringLiteral("0")}, {QStringLiteral("report_mode"), QStringLiteral("0")},
			{QStringLiteral("request_time_ms"), QString::number(QDateTime::currentMSecsSinceEpoch())},
			{QStringLiteral("go_live_session_id"), go_live_session(room_id)}});
	const bool ios = account->mobile && !android;
	if (ios) {
		// TikTok iOS 46.5.0's ping (IESLiveMTRecordStateApi): request_time_ms (an NSNumber double), status, room_id,
		// stream_id and, ending, reason_no 1 (the close button); a screen-share LIVE has no frame_rate/bit_rate.
		data = Params{{QStringLiteral("request_time_ms"), QString::number(QDateTime::currentMSecsSinceEpoch() + QRandomGenerator::global()->bounded(1000) / 1000.0, 'g', 16)},
			{QStringLiteral("status"), QString::number(status)}, {QStringLiteral("room_id"), room_id}, {QStringLiteral("stream_id"), stream_id}};
		if (status == 4) data.push_back({QStringLiteral("reason_no"), QStringLiteral("1")});
	}
	const QByteArray body = ios ? ios_form(data) : encode_params(data);
	QString last_error;
	for (const QString &host : webcast_hosts(*account)) {
		const SignedRequestResult response = signed_request(session, *account, "POST",
			QStringLiteral("https://%1/webcast/room/ping/anchor/").arg(host), params, body,
			"application/x-www-form-urlencoded; charset=UTF-8", ios ? Headers{{"response-format", "protobuf"}} : Headers{}, 2500);
		const QByteArray updated_cookies = session.cookies();
		if (!updated_cookies.isEmpty())
			account->cookie_jar = updated_cookies;
		if (!response.error.isEmpty()) {
			if (last_error.isEmpty()) last_error = response.error;
            if (!response.retryable) return response.error;
			continue;
		}
		const QString error = webcast_error(response.object, QStringLiteral("TikTok LIVE heartbeat"));
		if (!error.isEmpty()) {
            return error;
		}
		if (room_is_living)
			*room_is_living = response.object.value(QStringLiteral("status_code")).toVariant().toString()
				== QStringLiteral("4003150");
		bool first = false;
		if (account->mobile && status == 2) {
			std::lock_guard lock(go_live_mutex);
			first = !stream_status_started.contains(room_id);
			stream_status_started.insert(room_id);
		}
		// The app reports the push as started (stream_status 1) after its first ping.
		if (first) stream_status_sync(session, account, room_id, stream_id, 1);
		return {};
	}
	return last_error.isEmpty() ? QStringLiteral("TikTok LIVE heartbeat failed.") : last_error;
}

void pre_finish_sync(CurlSession &session, TikTokStudioAccountCredentials *account,
	const QString &room_id)
{
	// LIVE Studio and the Android app ask before finishing (iOS is not traced).
	if (!account || (account->mobile && !android_account(*account)))
		return;
	const QStringList hosts = webcast_hosts(*account);
	if (hosts.isEmpty())
		return;
	Params params = studio_params(*account);
	params.push_back({QStringLiteral("room_id"), room_id});
	// LIVE Studio sends this advisory request before the two finish pings.
	// Some accounts reject it even though the finish request succeeds.
	signed_request(session, *account, "GET",
		QStringLiteral("https://%1/webcast/room/anchor_pre_finish/").arg(hosts.front()),
		params, {}, "application/x-www-form-urlencoded; charset=UTF-8",
		account->mobile ? Headers{} : Headers{{"Accept", "application/json"}}, 2500);
	const QByteArray updated_cookies = session.cookies();
	if (!updated_cookies.isEmpty())
		account->cookie_jar = updated_cookies;
}

struct ContinuableRoomResult {
	QJsonObject room;
	QString host;
	QString error;
};

void update_session_cookies(CurlSession &session, TikTokStudioAccountCredentials *account)
{
	const QByteArray cookies = session.cookies();
	if (!cookies.isEmpty())
		account->cookie_jar = cookies;
}

ContinuableRoomResult continuable_room_sync(CurlSession &session,
	TikTokStudioAccountCredentials *account)
{
	ContinuableRoomResult result;
	const Params params = studio_params(*account);
	bool confirmed_no_active_room = false;
	bool tried_dns_fallbacks = false;
	auto hosts = webcast_hosts(*account);
	for (qsizetype index = 0; index < hosts.size(); ++index) {
		const auto host = hosts.at(index);
		const SignedRequestResult response = signed_request(session, *account, "GET",
			QStringLiteral("https://%1/webcast/room/continue/").arg(host), params);
		update_session_cookies(session, account);
		if (!response.error.isEmpty()) {
			if (!confirmed_no_active_room && result.error.isEmpty())
				result.error = response.error;
			if (!response.retryable) return result;
			if (response.dns_failure && !tried_dns_fallbacks) {
				hosts += webcast_hosts(*account, true);
				hosts.removeDuplicates();
				tried_dns_fallbacks = true;
			}
			continue;
		}
		const QString response_error = webcast_error(response.object,
			QStringLiteral("Recover TikTok LIVE"));
		if (!response_error.isEmpty()) {
			// /continue/ uses the normal stale-room response when there is no
			// resumable LIVE. That is a successful negative lookup, not a reason
			// to block creation of the next room. Keep checking fallback IDCs in
			// case another region still owns an active continuation.
			if (tiktok_studio_session_is_stale_error(response_error)) {
				confirmed_no_active_room = true;
				result.error.clear();
				continue;
			}
			if (tiktok_studio_session_requires_login(response_error) &&
				!confirmed_no_active_room) {
				result.error = response_error;
				return result;
			}
			if (!confirmed_no_active_room)
				result.error = response_error;
			return result;
		}
		const QJsonObject data = response.object.value(QStringLiteral("data")).toObject();
		const QJsonObject room = data.value(QStringLiteral("room")).toObject();
		if (!room.isEmpty()) {
			result.room = room;
			result.host = host;
			result.error.clear();
			return result;
		}
		confirmed_no_active_room = true;
		result.error.clear();
	}
	if (confirmed_no_active_room)
		result.error.clear();
	return result;
}

LiveSyncResult prepare_live_room_sync(CurlSession &session, TikTokStudioAccountCredentials account,
	const QJsonObject &room_payload, const QString &primary_host, bool send_prepare_heartbeat = true,
	bool require_dual_layout = false)
{
	LiveSyncResult result;
	const QJsonObject room = tiktok_studio_room_object(room_payload);
	const auto ownerHandle = [](const QJsonObject& roomData) {
		const auto owner = roomData.value("owner").toObject();
		for (const auto key : {"display_id", "unique_id", "username"}) {
			const auto handle = owner.value(key).toString().trimmed();
			if (!handle.isEmpty()) return handle;
		}
		return QString();
	};
	if (const auto handle = ownerHandle(room); !handle.isEmpty()) account.username = handle;
	const QJsonObject stream_url = room.value(QStringLiteral("stream_url")).toObject();
	const QJsonObject dual_stream_url = room.value(QStringLiteral("multi_stream_url")).toObject();
	update_session_cookies(session, &account);
    account.live_webcast_host = primary_host;
	result.live.account = account;
	result.live.room_id = room_id_from(room);
	result.live.stream_id = stream_id_from(room);
	result.live.owner_user_id = tiktok_studio_room_owner_id(room);
	result.error = split_stream_url(stream_url.value(QStringLiteral("rtmp_push_url")).toString(),
		&result.live.server, &result.live.key);
	const QString dual_push_url = dual_stream_url.value(QStringLiteral("rtmp_push_url")).toString();
	if (!dual_push_url.trimmed().isEmpty()) {
		const QString dual_error = split_stream_url(dual_push_url,
			&result.live.dual_server, &result.live.dual_key);
		if (!dual_error.isEmpty())
			result.error = dual_error;
	}
	if (!result.error.isEmpty() || result.live.room_id.isEmpty() || result.live.stream_id.isEmpty()) {
		if (result.error.isEmpty())
			result.error = QStringLiteral("TikTok did not return room and stream identifiers.");
		return result;
	}
	if (require_dual_layout && (result.live.dual_server.trimmed().isEmpty() ||
		result.live.dual_key.trimmed().isEmpty() ||
        (result.live.server == result.live.dual_server && result.live.key == result.live.dual_key))) {
		result.error = QStringLiteral("TikTok did not return the second stream URL required for Dual Layout.");
		return result;
	}
	if (result.live.owner_user_id.isEmpty())
		result.live.owner_user_id = account.user_id;
	if (result.live.owner_user_id.isEmpty()) {
		Params room_params = studio_params(account);
		room_params.push_back({QStringLiteral("room_id"), result.live.room_id});
		QStringList room_hosts{primary_host};
		room_hosts += webcast_hosts(account);
		room_hosts.removeAll(QString{});
		room_hosts.removeDuplicates();
		for (const QString &room_host : room_hosts) {
			const SignedRequestResult room_info = signed_request(session, account, "GET",
				QStringLiteral("https://%1/webcast/room/info/").arg(room_host), room_params);
			update_session_cookies(session, &account);
			if (!room_info.error.isEmpty() ||
				!webcast_error(room_info.object, QStringLiteral("TikTok room info")).isEmpty())
				continue;
			const auto info = tiktok_studio_room_object(room_info.object.value("data").toObject());
			result.live.owner_user_id = tiktok_studio_room_owner_id(info);
			if (const auto handle = ownerHandle(info); !handle.isEmpty()) account.username = handle;
			if (!result.live.owner_user_id.isEmpty())
				break;
		}
	}
	if (result.live.owner_user_id.isEmpty()) {
		result.error = QStringLiteral("TikTok did not return the account/anchor ID required for frame signing.");
		result.live.account = account;
		return result;
	}
	account.user_id = result.live.owner_user_id;
	// The Android app has no prepare state: its first ping says living once the push runs.
	if (send_prepare_heartbeat && !android_account(account))
		result.error = heartbeat_sync(session, &account, result.live.room_id, result.live.stream_id, 1);
	result.live.account = account;
	return result;
}

LiveSyncResult continuable_live_sync(TikTokStudioAccountCredentials account, bool resume)
{
	LiveSyncResult result;
	CurlSession session(account.cookie_jar);
	ensure_region_context(session, account);
	ContinuableRoomResult existing = continuable_room_sync(session, &account);
	if (existing.room.isEmpty()) {
		result.live.account = account;
		result.error = existing.error;
		if (resume && result.error.isEmpty())
			result.error = QStringLiteral("TikTok did not return a continuable LIVE session.");
		return result;
	}
	return prepare_live_room_sync(session, account, existing.room, existing.host, resume);
}

LiveSyncResult start_live_sync(TikTokStudioAccountCredentials account, const QString &title,
	const QString &hashtag_id, const QString &game_tag_id, bool mature, bool dual_layout, const TikTokLiveSettings& settings)
{
	LiveSyncResult result;
	CurlSession session(account.cookie_jar);
	ensure_region_context(session, account);
	ContinuableRoomResult existing = continuable_room_sync(session, &account);
	if (!existing.room.isEmpty())
		return prepare_live_room_sync(session, account, existing.room, existing.host, true, dual_layout);
	if (!existing.error.isEmpty()) {
		result.error = existing.error;
		result.live.account = account;
		return result;
	}

	const Params params = studio_params(account);
	Params data{{QStringLiteral("title"), title.trimmed().isEmpty() ? QStringLiteral("Gameplay") : title.trimmed()},
		{QStringLiteral("live_studio"), QStringLiteral("1")}, {QStringLiteral("gen_replay"), QStringLiteral("true")},
		{QStringLiteral("age_restricted"), mature ? QStringLiteral("4") : QStringLiteral("0")},
		{QStringLiteral("cover_uri"), QString()}, {QStringLiteral("close_room_when_close_stream"), QStringLiteral("false")},
		{QStringLiteral("hashtag_id"), hashtag_id.trimmed()},
		{QStringLiteral("game_tag_id"), game_tag_id.trimmed().isEmpty() ? QStringLiteral("0") : game_tag_id.trimmed()},
		{QStringLiteral("screenshot_cover_status"), QStringLiteral("1")},
		{QStringLiteral("multi_stream_scene"), dual_layout ? QStringLiteral("1") : QStringLiteral("0")},
		{QStringLiteral("chat_l2"), QStringLiteral("1")}, {QStringLiteral("star_comment_switch"), QStringLiteral("true")},
		{QStringLiteral("multi_stream_source"), QStringLiteral("1")},
		{QStringLiteral("is_group_live_session"), QStringLiteral("false")},
		{QStringLiteral("rtc_net_enabled"), QStringLiteral("false")}};
	QString go_live_session_id;
	if (account.mobile)
		data = mobile_create_form(title, hashtag_id, game_tag_id, account.device_profile, mature, QDateTime::currentMSecsSinceEpoch(), dual_layout, settings);
	if (android_account(account)) {
		// The app makes its go-live session ID at create; its create form is a HashMap too.
		go_live_session_id = new_go_live_session_id();
		data.append({QStringLiteral("go_live_session_id"), go_live_session_id});
		data = java_hashmap_order(data);
	}
    else {
        // Visible to everyone. LIVE Studio names a bitrate class only for a game.
        data.append(QPair<QString, QString>{"visible_scope_type", "0"});
        const auto game = game_tag_id.trimmed();
        if (!game.isEmpty() && game != "0") data.append(QPair<QString, QString>{"game_bitrate_type", "high"});
        data += tiktok_live_settings_fields(settings, false);
    }
    auto prepare_created = [&](const QJsonObject& room, const QString& host) {
        const auto conflict = tiktok_live_settings_conflict(settings, tiktok_studio_room_object(room));
        auto prepared = prepare_live_room_sync(session, account, room, host, conflict.isEmpty(), dual_layout);
        prepared.live.created_by_us = true;
        if (!go_live_session_id.isEmpty() && !prepared.live.room_id.isEmpty()) {
            std::lock_guard lock(go_live_mutex);
            go_live_sessions[prepared.live.room_id] = go_live_session_id;
        }
        // The caller ends this newly created room before any encoder packets
        // can be sent. Missing room_auth metadata is not a contradiction.
        if (!conflict.isEmpty()) prepared.error = conflict;
        return prepared;
    };
	const QByteArray body = encode_params(data);
	QString last_error;
	bool tried_dns_fallbacks = false;
	auto hosts = webcast_hosts(account);
	for (qsizetype index = 0; index < hosts.size(); ++index) {
		if (tiktok_cancel_requested()) break;
		const auto host = hosts.at(index);
		const SignedRequestResult response = signed_request(session, account, "POST",
			QStringLiteral("https://%1/webcast/room/create/").arg(host), params, body);
		update_session_cookies(session, &account);
		QString response_error = response.error;
		if (response_error.isEmpty())
			response_error = webcast_error(response.object, QStringLiteral("Create TikTok LIVE"));
		if (response_error.isEmpty()) {
			const QJsonObject room = tiktok_studio_room_object(
				response.object.value(QStringLiteral("data")).toObject());
            return prepare_created(room, host);
		}

		if (response.dns_failure) {
			if (last_error.isEmpty()) last_error = response_error;
			if (!tried_dns_fallbacks) {
				hosts += webcast_hosts(account, true);
				hosts.removeDuplicates();
				tried_dns_fallbacks = true;
			}
			continue;
		}

		last_error = response_error;
		if (!response.retryable) break;
        // A cancelled POST may already have created the room. Complete the
        // read-only recovery so the caller can still clean up that room.
        TikTokRequestCancellation recoverEvenIfCancelled(nullptr);
		ContinuableRoomResult recovered = continuable_room_sync(session, &account);
		if (!recovered.room.isEmpty()) {
            return prepare_created(recovered.room, recovered.host);
        }
		break;
	}
	result.live.account = account;
	result.error = last_error.isEmpty() ? QStringLiteral("TikTok LIVE could not be created.") : last_error;
	return result;
}

} // namespace

void refresh_tiktok_studio_version(TikTokStudioAccountCredentials &account)
{
    if (account.mobile) return;
    static std::mutex mutex;
    static QString cached = QString::fromLatin1(minimum_studio_version);
    static qint64 nextCheck = 0;
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = QDateTime::currentSecsSinceEpoch();
    if (now >= nextCheck && !tiktok_cancel_requested()) {
        CurlSession anonymous;
        try {
            const auto found = fetch_studio_version(anonymous);
            if (!found.isEmpty() && version_parts(found) > version_parts(cached)) cached = found;
            nextCheck = now + (found.isEmpty() ? 60 : 15 * 60);
        } catch (const std::exception&) { nextCheck = now + 60; }
    }
    // Preserve a newer previously discovered release during an outage.
    const auto saved = normalized_version(account.live_studio_version);
    account.live_studio_version = version_parts(saved) > version_parts(cached) ? saved : cached;
}

QString initialize_tiktok_account(TikTokStudioAccountCredentials &account)
{
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) return QStringLiteral("Could not initialize TikTok networking.");
    if (tiktok_session_cookie_header(account.cookie_jar).isEmpty())
        return QStringLiteral("The cookie file contains no valid TikTok cookies.");
    if (account.mobile) {
        try {
            const auto validId = [](const QString& id) {
                return !id.isEmpty() && std::all_of(id.begin(), id.end(), [](QChar c) { return c >= '0' && c <= '9'; }) &&
                    std::any_of(id.begin(), id.end(), [](QChar c) { return c >= '1' && c <= '9'; });
            };
            if ((!account.device_id.isEmpty() || !account.install_id.isEmpty()) &&
                (!validId(account.device_id) || !validId(account.install_id)))
                return "Enter both valid mobile IDs, or leave both blank for automatic setup.";
            // A new Android device takes the region chosen in settings (its SIM follows it).
            if (!account.preferred_region.isEmpty() && !mobile_is_ios(account.device_profile) &&
                account.device_profile.value("identifiers").toObject().value("android_id").toString().isEmpty()) {
                auto fingerprint = account.device_profile.value("fingerprint").toObject();
                if (fingerprint.value("region").toString().isEmpty()) fingerprint["region"] = account.preferred_region.toUpper();
                account.device_profile["fingerprint"] = fingerprint;
            }
            account.device_profile = complete_mobile_device_profile(account.device_profile);
            account.device_profile["device_id"] = account.device_id;
            account.device_profile["install_id"] = account.install_id;
            if (account.has_device()) return {};
            const auto request = prepare_mobile_registration(account.device_profile);
            // Registration is a bootstrap request and does not need account
            // cookies, RapidAPI, or request/frame signatures.
            CurlSession registration;
            QString error;
            const auto response = response_object(registration.request("POST", request.url.toEncoded(), request.headers,
                request.body, mobile_user_agent(account.device_profile), 25000), "Mobile device setup", &error);
            if (!error.isEmpty()) return error;
            error = webcast_error(response, "Mobile device setup");
            if (!error.isEmpty()) return error;
            if (tiktok_cancel_requested()) return "TikTok request cancelled.";
            auto registered = parse_mobile_registration(response);
            if (mobile_is_ios(account.device_profile)) {
                auto registrationInfo = registered.value("registration").toObject();
                registrationInfo["platform"] = "ios";
                const auto data = response.contains("data") ? response.value("data").toObject() : response;
                if (data.contains("device_token")) registrationInfo["device_token"] = data.value("device_token");
                registered["registration"] = registrationInfo;
            }
            for (auto it = registered.begin(); it != registered.end(); ++it) account.device_profile[it.key()] = it.value();
            account.device_id = registered.value("device_id").toString();
            account.install_id = registered.value("install_id").toString();
            return {};
        } catch (const std::exception& error) { return QString::fromUtf8(error.what()); }
    }
    refresh_tiktok_studio_version(account);
    if (account.has_device()) return {};
    CurlSession session(account.cookie_jar);
    return register_device(session, &account);
}

TikTokStudioLive create_tiktok_live(TikTokStudioAccountCredentials account,
    const QString &title, const QString &topic_id, const QString &game_id, bool mature, QString *error, bool dual_layout,
    const TikTokLiveSettings& settings)
{
    if (!settings.Valid()) { *error = "Choose Off, Own brand, Third-party brand, or Both for content disclosure."; return {}; }
    if (dual_layout && account.mobile && mobile_is_ios(account.device_profile)) {
        *error = "iOS supports single-canvas LIVE only."; return {};
    }
    if (dual_layout && account.mobile && account.device_profile.value("broadcast_type").toString("video") != "video") {
        *error = "Dual layout requires Camera LIVE on Android."; return {};
    }
    if (dual_layout) {
        *error = check_tiktok_dual_access(account);
        if (!error->isEmpty()) return {};
    }
    auto result = start_live_sync(std::move(account), title, topic_id, topic_id == "5" ? game_id : QStringLiteral("0"), mature, dual_layout, settings);
    *error = result.error;
    return result.live;
}

TikTokDualAccess lookup_tiktok_dual_access(TikTokStudioAccountCredentials account)
{
    if (account.mobile && mobile_is_ios(account.device_profile)) return {false, "iOS dual layout has not been verified."};
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) return {std::nullopt, "Could not initialize TikTok networking."};
    if (!account.mobile) {
        if (account.device_id.isEmpty()) account.device_id = "0";
        if (account.install_id.isEmpty()) account.install_id = "0";
    }
    CurlSession session(account.cookie_jar);
    ensure_region_context(session, account);
    auto flag = [](const QJsonValue& v) -> std::optional<bool> {
        if (v.isBool()) return v.toBool();
        if (v.isDouble() && (v.toDouble() == 0 || v.toDouble() == 1)) return v.toDouble() == 1;
        if (v.isString()) {
            const auto value = v.toString().trimmed().toLower();
            if (value == "true" || value == "1") return true;
            if (value == "false" || value == "0") return false;
        }
        return std::nullopt;
    };
    QString firstError;
    for (const auto& host : webcast_hosts(account)) {
        if (tiktok_cancel_requested()) break;
        auto params = studio_params(account);
        params.append(QPair<QString, QString>{"scene", "1"});
        const auto dual = signed_request(session, account, "GET", "https://" + host + "/webcast/game/basic/create_info/", params);
        auto detail = dual.error.isEmpty() ? webcast_error(dual.object, "Dual layout") : dual.error;
        if (!detail.isEmpty()) {
            if (!dual.retryable) return {std::nullopt, detail};
            if (firstError.isEmpty()) firstError = detail;
            continue;
        }
        // The original app's successful_data rejects replies without an
        // explicit success status; a data-shaped error cannot unlock dual.
        if (dual.object.value("status_code").toVariant().toString() != "0") continue;
        const auto d = dual.object.value("data").toObject();
        const auto multi = flag(d.value("allow_multi_stream"));
        if (!multi) continue;
        if (!*multi) return {false, QStringLiteral("Dual layout is not unlocked for this TikTok account.")};
        const auto threshold = signed_request(session, account, "GET", "https://" + host + (account.mobile ? "/webcast/anchor_tool/threshold/check/" : "/webcast/anchor_tool/threshold/check"),
            studio_params(account));
        detail = threshold.error.isEmpty() ? webcast_error(threshold.object, "Dual layout") : threshold.error;
        const bool thresholdSuccess = detail.isEmpty() && threshold.object.value("status_code").toVariant().toString() == "0";
        const auto t = thresholdSuccess ? threshold.object.value("data").toObject() : QJsonObject{};
        const auto allowed = flag(t.value("allowed")), used = flag(t.value("dual_canvas_used"));
        if (!account.mobile) {
            // Studio defaults absent threshold flags to true and treats a
            // failed optional threshold lookup as adding no restriction.
            if (!thresholdSuccess || allowed.value_or(true) || used.value_or(true)) return {true, {}};
            const auto settings = signed_request(session, account, "GET", "https://" + host + "/webcast/game/studio/setting/", studio_params(account));
            if (settings.error.isEmpty() && settings.object.value("status_code").toVariant().toString() == "0") {
                const auto enable = settings.object.value("data").toObject().value("sensitive_restricted_config").toObject().value("enable");
                if (flag(enable) == false) return {true, {}};
            }
            const QByteArray body = QJsonDocument(QJsonObject{{"item_name", QJsonArray{"source_access_whitelist"}}}).toJson(QJsonDocument::Compact);
            const auto access = signed_request(session, account, "POST", "https://" + host + "/webcast/game/basic/list_check/", studio_params(account), body, "application/json");
            if (access.error.isEmpty() && access.object.value("status_code").toVariant().toString() == "0" &&
                flag(access.object.value("data").toObject().value("in_list").toObject().value("source_access_whitelist")).value_or(false)) return {true, {}};
        } else {
            // Android retains its strict, independently verified unlock gate.
            if (!detail.isEmpty()) {
                if (!threshold.retryable) return {std::nullopt, detail};
                if (firstError.isEmpty()) firstError = detail;
                continue;
            }
            if (!thresholdSuccess || (!allowed && !used)) continue;
            if (allowed.value_or(false) || used.value_or(false)) return {true, {}};
        }
        const int days = t.value("days_to_reach").toVariant().toInt();
        if (*multi && days > 0) return {false, QString("Dual layout is locked by the new-user restriction. Go LIVE %1 more time(s) for 25 minutes each on LIVE Studio. Validation may take up to 48 hours.").arg(days)};
        return {false, QStringLiteral("Dual layout is not unlocked for this TikTok account.")};
    }
    return {std::nullopt, firstError.isEmpty() ? "Could not verify dual-layout access. Check your cookies and RapidAPI key, then refresh." : firstError};
}
QString check_tiktok_dual_access(TikTokStudioAccountCredentials account)
{
    const auto result = lookup_tiktok_dual_access(std::move(account));
    return result.available.value_or(false) ? QString() : result.reason;
}

QVector<TikTokStudioGameTag> fetch_tiktok_game_tags(const QByteArray &cookie_jar, QString *error)
{
    error->clear();
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) { *error = "Could not initialize TikTok networking."; return {}; }
    CurlSession session(cookie_jar);
    TikTokStudioAccountCredentials account; account.cookie_jar = cookie_jar;
    const auto query = encode_params({{"webcast_sdk_version", StudioWebcastSdkVersion(account.live_studio_version)}});
    const auto hosts = webcast_hosts(account);
    for (const auto &host : hosts) {
        if (tiktok_cancel_requested()) { *error = "TikTok request cancelled."; return {}; }
        const auto response = session.request("GET",
            request_url(QStringLiteral("https://%1/webcast/room/hashtag/list/").arg(host), query),
            studio_headers(StudioRequest::App, "GET", {}, account), {}, studio_user_agent(minimum_studio_version), 15000);
        error->clear();
        const auto payload = response_object(response, "Load TikTok games", error);
        if (!error->isEmpty()) continue;
        *error = webcast_error(payload, "Load TikTok games");
        if (!error->isEmpty()) continue;
        const auto tags = parse_tiktok_studio_game_tags(payload);
        if (!tags.isEmpty()) return tags;
        *error = "TikTok returned an empty game list.";
    }
    return {};
}

QString update_tiktok_live_category(TikTokStudioAccountCredentials account, const QString &room_id,
    const QString &anchor_id, const QString &topic_id, const QString &game_id)
{
    const QString cleanRoom = room_id.trimmed();
    const QString cleanAnchor = anchor_id.trimmed();
    const QString cleanTopic = topic_id.trimmed();
    const QString cleanGame = game_id.trimmed();
    if (cleanRoom.isEmpty() || cleanAnchor.isEmpty())
        return QStringLiteral("Missing active LIVE room or account ID.");
    if (cleanTopic.isEmpty())
        return QStringLiteral("Choose a category before updating.");
    const bool isGaming = cleanTopic == QStringLiteral("5");
    if (isGaming && (cleanGame.isEmpty() || cleanGame == QStringLiteral("0")))
        return QStringLiteral("Choose a game for the Gaming category.");
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) return QStringLiteral("Could not initialize TikTok networking.");
    CurlSession session(account.cookie_jar);
    ensure_region_context(session, account);
    const Params form{
        {QStringLiteral("room_id"), cleanRoom},
        {QStringLiteral("anchor_id"), cleanAnchor},
        {QStringLiteral("hashtag_id"), isGaming ? QStringLiteral("0") : cleanTopic},
        {QStringLiteral("game_tag_id"), isGaming ? cleanGame : QStringLiteral("0")},
    };
    const QByteArray body = encode_params(form);
    QString firstError;
    for (const auto &host : webcast_hosts(account)) {
        if (tiktok_cancel_requested()) return QStringLiteral("TikTok request cancelled.");
        const auto response = signed_request(session, account, "POST",
            QStringLiteral("https://%1/webcast/room/hashtag/set/").arg(host),
            studio_params(account), body);
        QString detail = response.error.isEmpty() ? webcast_error(response.object, "Update LIVE category") : response.error;
        if (detail.isEmpty() && response.object.value(QStringLiteral("status_code")).toVariant().toString() == QStringLiteral("0"))
            return {};
        if (detail.isEmpty()) detail = QStringLiteral("TikTok rejected the category update.");
        if (!response.retryable) return detail;
        if (firstError.isEmpty()) firstError = detail;
    }
    return firstError.isEmpty() ? QStringLiteral("Could not update TikTok LIVE category.") : firstError;
}

TikTokTncState tiktok_tnc_state(const TikTokStudioAccountCredentials &account)
{
    const auto maps = discover_domains(account);
    TikTokTncState state;
    std::lock_guard lock(routing_mutex);
    const auto found = dispatch_cache.constFind(tiktok_routing_cache_key(account));
    if (found != dispatch_cache.cend()) { state.etag = found->etag; state.abtest = found->abtest; }
    state.maps = maps;
    return state;
}

QString tiktok_tnc_host(const TikTokStudioAccountCredentials &account, const QString &host)
{
    const auto resolved = tiktok_resolve_host(host, discover_domains(account));
    return resolved.isEmpty() ? host : resolved;
}

// Gecko's v7 package check (POST /gecko/server/v7/package, routed by TNC), signed like the app's other
// Android requests. Gecko's URLs carry the common parameters without the webcast-only ones.
QJsonObject tiktok_gecko_check(TikTokStudioAccountCredentials &account, const QByteArray &body, QString *error)
{
    CurlSession session(account.cookie_jar);
    Params params;
    for (const auto &param : studio_params(account))
        if (!QStringList{"webcast_sdk_version", "webcast_language", "webcast_locale", "effect_sdk_version",
                "current_network_quality_info", "priority_region"}.contains(param.first)) params.push_back(param);
    const QString host = tiktok_tnc_host(account, QStringLiteral("gecko-va.tiktokv.com"));
    const auto response = signed_request(session, account, "POST", QStringLiteral("https://%1/gecko/server/v7/package").arg(host),
        params, body, "application/json", {}, 15000);
    if (!response.error.isEmpty() && error) *error = response.error;
    return response.object;
}

// A public Gecko package from TikTok's CDN, with what TTNet sends to a host outside the app's cookie hosts:
// no Cookie, no TokenFactory headers and no X-SS-REQ-TICKET; the request tag without rs=, which TTNet's
// native side ends with s=-1;p=0.
QByteArray tiktok_cdn_download(const TikTokStudioAccountCredentials &account, const QString &url, QString *error)
{
    CurlSession session;
    const QJsonObject release = tiktok_android_release();
    const auto version = [&](const char *key) { return release.value(key).toString().toUtf8(); };
    Headers headers{{"x-bd-kmsv", "0"}, {"x-tt-pba-encode", android_pba_encode}, {"oec-cs-si-a", "2"},
        {"oec-cs-sdk-version", version("oec_cs_sdk_version")}, {"oec-vc-sdk-version", version("oec_vc_sdk_version")},
        {"x-vc-bdturing-sdk-version", version("bdturing_sdk_version")}, {"x-tt-request-tag", "n=0;nr=011;bg=0;s=-1;p=0"},
        {"rpc-persist-pyxis-policy-v-tnc", "1"}};
    if (const QByteArray trace = studio_trace_id(account.device_id, 1233); !trace.isEmpty())
        headers.push_back({"x-tt-trace-id", trace});
    headers += Headers{{"User-Agent", mobile_user_agent(account.device_profile)}, {"Accept-Encoding", "gzip, deflate, br"},
        {"Accept", ""}};   // no value: libcurl leaves out its own "Accept: */*"
    const auto response = session.request("GET", url.toUtf8(), headers, {}, mobile_user_agent(account.device_profile), 30000);
    if (!response.error.isEmpty() || response.status != 200) {
        if (error) *error = response.error.isEmpty() ? QStringLiteral("HTTP %1").arg(response.status) : response.error;
        return {};
    }
    return response.body;
}

QString ping_tiktok_live(TikTokStudioLive &live, int status)
{
    CurlSession session(live.account.cookie_jar);
    return heartbeat_sync(session, &live.account, live.room_id, live.stream_id, status);
}

// POST /webcast/room/uplink/: the Android app's fallback for room-socket messages while its socket is
// down (LiveWebSocketApi.fallbackSendMessage), in its Retrofit field order with OkHttp's form encoding.
QString send_tiktok_room_uplink(TikTokStudioLive &live, qint64 seq_id, quint32 service, const QByteArray &payload,
    const QString &msg_id, qint64 request_time_ms)
{
    CurlSession session(live.account.cookie_jar);
    const QList<QPair<QByteArray, QByteArray>> fields{{"seq_id", QByteArray::number(seq_id)},
        {"service", QByteArray::number(service)}, {"method", "1"}, {"payload_encoding", "pb_base64"},
        {"payload", payload.toBase64()}, {"header_msg_id", msg_id.toUtf8()},
        {"request_time_ms", QByteArray::number(request_time_ms)}, {"trace_enable", "0"}};
    QByteArray body;
    for (const auto &[key, value] : fields)
        // TTNet's Retrofit form uses Java's URLEncoder: letters, digits and ".-*_" stay, the rest is escaped.
        body += (body.isEmpty() ? "" : "&") + key + '=' + QUrl::toPercentEncoding(QString::fromUtf8(value), "*", "~");
    QString last_error;
    for (const QString &host : webcast_hosts(live.account)) {
        const SignedRequestResult response = signed_request(session, live.account, "POST",
            QStringLiteral("https://%1/webcast/room/uplink/").arg(host), studio_params(live.account), body,
            "application/x-www-form-urlencoded; charset=UTF-8", {}, 5000);
        const QByteArray updated_cookies = session.cookies();
        if (!updated_cookies.isEmpty()) live.account.cookie_jar = updated_cookies;
        if (!response.error.isEmpty()) {
            if (last_error.isEmpty()) last_error = response.error;
            if (!response.retryable) return response.error;
            continue;
        }
        return webcast_error(response.object, QStringLiteral("TikTok LIVE status"));
    }
    return last_error.isEmpty() ? QStringLiteral("TikTok LIVE status failed.") : last_error;
}

TikTokLiveStats fetch_tiktok_live_stats(TikTokStudioAccountCredentials account, const QString& room)
{
    if (room.isEmpty() || account.cookie_jar.isEmpty() || tiktok_cancel_requested()) return {};
    CurlSession session(account.cookie_jar);
    auto params = studio_params(account);
    params.push_back({"room_id", room});
    const auto hosts = webcast_hosts(account);
    const auto read = [&](const QString& endpoint, const char* key) -> QJsonObject {
        for (const auto& host : hosts) {
            if (tiktok_cancel_requested()) break;
            if (!is_tiktok_session_host(host)) continue;
            const auto response = signed_request(session, account, "GET",
                "https://" + host + "/webcast/game/studio/" + endpoint, params, {},
                "application/x-www-form-urlencoded; charset=UTF-8", {}, 5000);
            update_session_cookies(session, &account);
            if (response.error.isEmpty() && webcast_error(response.object, "TikTok LIVE stats").isEmpty()) {
                const auto record = response.object.value("data").toObject().value(key).toObject();
                const auto roomId = record.value("room_id");
                if (roomId.isUndefined() || roomId.toVariant().toString() == room) return record;
            }
            if (!response.retryable) break;
        }
        return {};
    };
    const auto count = [](const QJsonObject& data, const char* key) -> std::optional<quint64> {
        const auto value = data.value(key);
        if (value.isString()) {
            bool ok = false;
            const auto number = value.toString().toULongLong(&ok);
            if (ok) return number;
        } else if (const auto number = value.toInteger(-1); number >= 0) {
            return static_cast<quint64>(number);
        }
        return {};
    };
    const auto totals = read("realtime_stats/", "room_stats");
    const auto trends = read("trends_stats/", "room_trends_stats");
    return {count(trends, "room_user_count"), count(totals, "live_watch_cnt"),
        count(totals, "live_comment_cnt"), count(totals, "live_like_cnt"),
        count(totals, "room_share_cnt"), count(totals, "live_new_fans_ucnt")};
}

QJsonArray lookup_tiktok_tns_game_programs(const QString& topic_id, const QString& game_id, const QString& game_name)
{
    bool validId = false;
    const auto id = game_id.toULongLong(&validId);
    if (topic_id != "5" || !validId || !id || game_name.trimmed().isEmpty() || tiktok_cancel_requested()) return {};

    static std::mutex mutex;
    static DiscordGamePrograms games;
    static bool loaded = false;
    std::lock_guard lock(mutex);
    if (tiktok_cancel_requested()) return {};
    if (!loaded) {
        // Public mapping only: no TikTok cookies, credentials, or signer calls.
        CurlSession discovery;
        const auto response = discovery.request("GET", "https://cdn.discordapp.com/detectables/games-v1.json",
            {{"Accept", "application/json"}}, {}, "obs-multi-rtmp", 5000);
        if (!response.error.isEmpty() || response.status != 200 || tiktok_cancel_requested()) return {};
        const auto document = QJsonDocument::fromJson(response.body);
        if (!document.isArray()) return {};
        games = parse_discord_game_programs(document.array());
        loaded = !games.isEmpty();
    }
    return discord_game_programs_for_name(games, game_name);
}

TikTokTnsIntervals fetch_tiktok_tns_intervals(TikTokStudioLive& live)
{
    auto& account = live.account;
    TikTokTnsIntervals intervals;
    if (account.mobile || !is_tiktok_session_host(account.live_webcast_host)) return intervals;

    CurlSession session(account.cookie_jar);
    auto params = studio_params(account);
    params.append(QPair<QString, QString>{"scene", "1"});
    const auto response = signed_request(session, account, "GET",
        "https://" + account.live_webcast_host + "/webcast/game/basic/create_info/", params);
    update_session_cookies(session, &account);
    if (!response.error.isEmpty() || response.object.value("status_code").toVariant().toString() != "0")
        return intervals;

    const auto data = response.object.value("data").toObject();
    const auto positiveMs = [&data](const char* key, int fallback) {
        const auto field = data.value(QLatin1String(key));
        if (field.isDouble()) {
            const auto value = field.toInt();
            return value > 0 ? value : fallback;
        }
        bool ok = false;
        const auto value = field.toString().toLongLong(&ok);
        return ok && value > 0 && value <= std::numeric_limits<int>::max() ? static_cast<int>(value) : fallback;
    };
    intervals.collectMs = positiveMs("cli_tns_collect_interval_ms", intervals.collectMs);
    intervals.reportMs = positiveMs("tns_report_interval_ms", intervals.reportMs);
    return intervals;
}

bool report_tiktok_tns(TikTokStudioLive& live, const QJsonArray& details)
{
    auto& account = live.account;
    if (account.mobile || live.owner_user_id.isEmpty() || live.room_id.isEmpty() || details.isEmpty() ||
        !is_tiktok_session_host(account.live_webcast_host)) return false;

    // Keyboard, mouse and voice activity are not measured here, so none is claimed.
    const QJsonObject operation{{"is_allow_collect", 0}, {"keyboard_signal", 0}, {"mouse_signal", 0},
        {"controller_signal", 0}, {"has_stream_deck_app", 0}, {"vad_signal", 0}};
    const QJsonObject payload{{"user_id", live.owner_user_id}, {"room_id", live.room_id},
        {"details", details}, {"operation_info", operation}};
    CurlSession session(account.cookie_jar);
    const auto response = signed_request(session, account, "POST",
        "https://" + account.live_webcast_host + "/webcast/game/tns/piracy_info/", studio_params(account),
        QJsonDocument(payload).toJson(QJsonDocument::Compact), "application/json", {}, 5000);
    update_session_cookies(session, &account);
    return response.error.isEmpty() && webcast_error(response.object, "TikTok LIVE source report").isEmpty();
}

QByteArray tiktok_decode_http_content(const QByteArray &body, const QByteArray &encoding, bool *ok)
{
    return decode_content(body, encoding, ok);
}

QString end_tiktok_live(TikTokStudioLive &live)
{
    if (live.room_id.isEmpty()) return {};
    CurlSession session(live.account.cookie_jar);
    pre_finish_sync(session, &live.account, live.room_id);
    const QString first = heartbeat_sync(session, &live.account, live.room_id, live.stream_id, 4);
    if (live.account.mobile) {
        // Both apps send one finish ping (retried once when it fails), then stream_status 3.
        QString finish = first;
        if (!finish.isEmpty() && !tiktok_studio_session_is_stale_error(finish))
            finish = heartbeat_sync(session, &live.account, live.room_id, live.stream_id, 4);
        if (finish.isEmpty())
            stream_status_sync(session, &live.account, live.room_id, live.stream_id, 3);
        if (finish.isEmpty() || tiktok_studio_session_is_stale_error(finish)) {
            live.room_id.clear();
            return {};
        }
        return finish;
    }
    // LIVE Studio sends one finish heartbeat, and repeats it only when that failed.
    if (!live.account.mobile && (first.isEmpty() || tiktok_studio_session_is_stale_error(first))) {
        live.room_id.clear();
        return {};
    }
    const QString second = heartbeat_sync(session, &live.account, live.room_id, live.stream_id, 4);
    if (first.isEmpty() || second.isEmpty() || tiktok_studio_session_is_stale_error(first) ||
        tiktok_studio_session_is_stale_error(second)) {
        live.room_id.clear();
        return {};
    }
    return second;
}

QByteArray read_tiktok_cookie_file(const QString &path, QString *error)
{
    error->clear();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 4 * 1024 * 1024) {
        *error = QStringLiteral("The cookie file is unreadable or exceeds 4 MiB.");
        return {};
    }
    const auto bytes = file.readAll().trimmed();
    QByteArray jar;
    if (bytes.startsWith('[') || bytes.startsWith('{')) {
        QJsonParseError parseError;
        const auto document = QJsonDocument::fromJson(bytes, &parseError);
        auto cookies = document.isArray() ? document.array() : document.object().value("cookies").toArray();
        if (parseError.error != QJsonParseError::NoError || cookies.isEmpty()) {
            *error = QStringLiteral("Expected a browser cookie JSON array, a cookies object, or a Netscape cookie file.");
            return {};
        }
        for (const auto &value : cookies) {
            const auto cookie = value.toObject();
            const auto domainValue = cookie.value("domain");
            if (!domainValue.isUndefined() && !domainValue.isString()) continue;
            QByteArray domain = domainValue.toString().trimmed().toLower().toUtf8();
            // TiktokStreaming saves Requests cookies with no domain after
            // loading name/value pairs. Scope these to TikTok for curl.
            if (domain.isEmpty()) domain = "tiktok.com";
            if (domain.startsWith('.')) domain.remove(0, 1);
            if (!is_tiktok_session_host(QString::fromUtf8(domain))) continue;
            const auto name = cookie.value("name").toString().toUtf8();
            const auto content = cookie.value("value").toString().toUtf8();
            auto cookiePath = cookie.value("path").toString("/").toUtf8();
            bool safe = true;
            for (const auto &field : {domain, name, content, cookiePath})
                if (field.contains('\n') || field.contains('\r') || field.contains('\t') || field.contains('\0')) safe = false;
            if (!safe) continue;
            // Session import: only TikTok domains are retained. Curl keeps refreshes in memory.
            jar += '.' + domain + "\tTRUE\t" + cookiePath + "\tTRUE\t0\t" + name + '\t' + content + '\n';
        }
    } else {
        for (const auto &line : bytes.split('\n')) {
            auto fields = line.trimmed().split('\t');
            if (fields.size() != 7) continue;
            auto domain = fields[0];
            if (domain.startsWith("#HttpOnly_")) domain.remove(0, 10);
            if (domain.startsWith('.')) domain.remove(0, 1);
            if (is_tiktok_session_host(QString::fromUtf8(domain))) jar += line.trimmed() + '\n';
        }
    }
    const auto header = tiktok_session_cookie_header(jar);
    if (header.isEmpty() || (tiktok_cookie_value(jar, "sessionid").isEmpty() &&
        tiktok_cookie_value(jar, "sessionid_ss").isEmpty() && tiktok_cookie_value(jar, "sid_tt").isEmpty())) {
        *error = QStringLiteral("The cookie file contains no TikTok login session. Export cookies after signing into TikTok.");
        return {};
    }
    return jar;
}

QJsonObject lookup_tiktok_account_identity(TikTokStudioAccountCredentials& account, QString *error)
{
    error->clear();
    CurlSession session(account.cookie_jar);
    if (account.device_id.isEmpty() && !account.mobile) account.device_id = "0";
    Params params = account.mobile ? studio_params(account) : passport_signed({
        {"device_id", account.device_id}, {"aid", "8311"}, {"account_sdk_source", "web"},
        {"sdk_version", "2.1.9"}, {"verifyFp", "verify_" + account.device_id},
        {"webcast_sdk_version", StudioWebcastSdkVersion(account.live_studio_version)}});
    if (account.mobile)
        params.removeIf([](const auto& param) { return param.first == "webcast_sdk_version"; });
    // LIVE Studio's page sends a Referer; the Android app sends none.
    const Headers headers = account.mobile ? Headers{} : Headers{{"Referer", "https://www.tiktok.com/ucenter_web/live_studio/login"}};
    // LIVE Studio checks the login on www.tiktok.com. The API hosts remain as a fallback.
    auto hosts = api_hosts(account);
    if (!account.mobile) hosts.prepend(QStringLiteral("www.tiktok.com"));
    for (const auto &host : hosts) {
        if (tiktok_cancel_requested()) return {};
        const bool studio = !account.mobile && host == QStringLiteral("www.tiktok.com");
        const auto response = signed_request(session, account, studio ? "POST" : "GET",
            QStringLiteral("https://%1/passport/account/info/v2/").arg(host), studio ? studio_params(account) : params,
            studio ? encode_params({{"aid", "8311"}, {"language", "en"}, {"need_group_app_id", "1"}}) : QByteArray{},
            studio ? "application/x-www-form-urlencoded; charset=UTF-8" : "application/x-www-form-urlencoded", headers, 10000);
        if (!response.error.isEmpty()) {
            if (error->isEmpty()) *error = response.error;
            if (!response.retryable) return {};
            continue;
        }
        error->clear();
        *error = webcast_error(response.object, "TikTok account lookup");
        if (!error->isEmpty()) return {};
        const auto data = response.object.value("data").toObject();
        const auto status = data.value("error_code").toVariant().toString();
        if (!status.isEmpty() && status != "0") {
            *error = QStringLiteral("TikTok rejected the account lookup: %1 (TikTok status %2).").arg(tiktok_api_message(response.object), status);
            return {};
        }
        account.store_region = tiktok_country_code(data.value("region").toString());
        ensure_region_context(session, account);
        account.cookie_jar = session.cookies();
        return data;
    }
    if (error->isEmpty()) *error = "TikTok did not return account details.";
    return {};
}

QString lookup_tiktok_username(TikTokStudioAccountCredentials account, QString* error)
{
    const auto data = lookup_tiktok_account_identity(account, error);
    for (const auto key : {"username", "unique_id", "screen_name", "name"}) {
        const auto username = data.value(key).toString().trimmed();
        if (!username.isEmpty()) return username;
    }
    if (error->isEmpty()) *error = "TikTok did not return a username.";
    return {};
}

namespace {
Params studio_chat_params(const TikTokStudioAccountCredentials& account, const QString& room,
    const QString& cursor, const QString& internalExt)
{
    const auto timezone = account.device_profile.value("fingerprint").toObject().value("timezone_name")
        .toString(QString::fromUtf8(QTimeZone::systemTimeZoneId()));
    return {
        {"aid", "8311"}, {"app_language", "en"}, {"app_name", "tiktok_live_studio"},
        {"browser_language", "en-US"}, {"browser_name", "Mozilla"}, {"browser_online", "true"},
        {"browser_platform", "Win32"}, {"browser_version", studio_browser_version(account.live_studio_version)},
        {"channel", "studio"}, {"cookie_enabled", "true"}, {"cursor", cursor}, {"debug", "false"},
        {"device_id", account.device_id.isEmpty() ? QStringLiteral("0") : account.device_id},
        {"device_platform", "web"}, {"did_rule", "0"}, {"fetch_rule", "1"}, {"force_https", "false"},
        {"history_comment_cursor", ""}, {"host", "https://webcast.tiktokv.com"}, {"identity", "anchor"},
        {"internal_ext", internalExt}, {"last_rtt", "0"}, {"live_id", "12"}, {"resp_content_type", "protobuf"},
        {"room_id", room}, {"screen_height", "1080"}, {"screen_width", "1920"},
        {"sup_ws_ds_opt", "1"}, {"tz_name", timezone}, {"version_code", "300400"},
    };
}
}

TikTokChatBatch FetchTikTokChat(TikTokStudioAccountCredentials& account, const QString& room,
    const QString& cursor, const QString& internalExt)
{
    if (room.isEmpty() || account.cookie_jar.isEmpty() || tiktok_cancel_requested()) return {};
    account.mobile = false;
    const auto params = studio_chat_params(account, room, cursor, internalExt);
    CurlSession session(account.cookie_jar);
    for (const auto& host : webcast_hosts(account)) {
        if (tiktok_cancel_requested()) break;
        if (!is_tiktok_session_host(host)) continue;
        const auto response = signed_request(session, account, "GET", "https://" + host + "/webcast/im/fetch/",
            params, {}, "application/x-www-form-urlencoded; charset=UTF-8", {}, 12000, true);
        const auto cookies = session.cookies();
        if (!cookies.isEmpty()) account.cookie_jar = cookies;
        if (response.error.isEmpty()) {
            auto batch = DecodeTikTokChatBatch(response.binary);
            if (batch.valid) account.live_webcast_host = host;
            return batch;
        }
        if (!response.retryable) break;
    }
    return {};
}

TikTokChatRoute MakeTikTokChatRoute(const TikTokStudioAccountCredentials& account, const QString& room,
    const TikTokChatBatch& bootstrap, const QString& cursor, const QString& internalExt)
{
    QUrl server(bootstrap.pushServer, QUrl::StrictMode);
    const auto host = server.host().toLower();
    const auto path = server.path();
    if (!bootstrap.valid || bootstrap.routeToken.isEmpty() || !server.isValid() || server.scheme() != "wss" ||
        !server.userInfo().isEmpty() || server.hasFragment() || server.port(443) != 443 || !host.startsWith("webcast") ||
        !(host.endsWith(".tiktokv.com") || host.endsWith(".tiktokv.us") || host.endsWith(".tiktokv.eu")) ||
        (path != "/webcast/im/ws_proxy/ws_reuse_supplement/" && path != "/webcast/im/ws_proxy/ws_reuse_supplement"))
        return {};
    auto params = studio_chat_params(account, room, cursor, internalExt);
    params.removeIf([](const auto& item) {
        return item.first == "resp_content_type" || item.first == "fetch_rule" ||
            item.first == "history_comment_cursor" || item.first == "last_rtt";
    });
    params += Params{{"compress", "gzip"}, {"heartbeatDuration", "0"}, {"imprp", ""},
        {"update_version_code", "1.3.0"}, {"webcast_sdk_version", "1.3.0"}, {"wrss", bootstrap.routeToken}};
    server.setQuery(QString::fromLatin1(encode_params(params)), QUrl::StrictMode);
    return {server, studio_user_agent(account.live_studio_version), tiktok_session_cookie_header(account.cookie_jar)};
}

QJsonObject tiktok_safety_request(TikTokStudioAccountCredentials& account, const QString& endpoint,
    const QJsonObject& fields, bool post, QString* error)
{
    error->clear();
    const QStringList reads{"eco/violation_list/", "perception/violation/info/"};
    const QStringList posts{"eco/appeal_detail/", "eco/check_appeal/", "eco/appeal/", "perception/appeal/"};
    if (!(post ? posts : reads).contains(endpoint)) { *error = "Unsupported LIVE safety request."; return {}; }
    CurlSession session(account.cookie_jar);
    ensure_region_context(session, account);
    auto params = studio_params(account);
    if (endpoint == "eco/violation_list/" && !account.mobile) {
        params = {{"aid", "8311"}, {"webcast_sdk_version", StudioWebcastSdkVersion(account.live_studio_version)}};
        if (!account.device_id.isEmpty()) params.push_back({"device_id", account.device_id});
        if (!account.install_id.isEmpty()) params.push_back({"iid", account.install_id});
    }
    if (!post) {
        for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) params.push_back({it.key(), it.value().toVariant().toString()});
        if (endpoint != "eco/violation_list/") {
            params.removeIf([](const auto& item) { return item.first == "language"; });
            params.push_back({"language", "en"});
        }
    }
    const auto body = post ? QJsonDocument(fields).toJson(QJsonDocument::Compact) : QByteArray();
    const auto hosts = webcast_hosts(account);
    for (const auto& host : hosts) {
        if (tiktok_cancel_requested()) { *error = "TikTok request cancelled."; return {}; }
        const auto response = signed_request(session, account, post ? "POST" : "GET",
            "https://" + host + "/webcast/" + endpoint, params, body,
            post ? "application/json" : "application/x-www-form-urlencoded; charset=UTF-8");
        account.cookie_jar = session.cookies();
        if (response.error.isEmpty()) {
            error->clear();
            account.live_webcast_host = host;
            return response.object;
        }
        *error = response.error;
        if (post || !response.retryable) break;
    }
    if (error->isEmpty()) *error = "TikTok safety service is unavailable.";
    return {};
}

namespace {
Headers qr_headers()
{
    return {{"Accept", "application/json, text/javascript"},
        {"Referer", "https://www.tiktok.com/ucenter_web/live_studio/login"},
        {"TT-Ticket-Guard-Public-Key", "BHTyDu4GfY+Se8QoOlL22ARkOv4aLE5LBCk8eSiJ6K5N5m8Wg3cPeVYWVYNDrJ3hsRmaVCgNl/AKbMW67VBievw="},
        {"TT-Ticket-Guard-Version", "2"}, {"TT-Ticket-Guard-Web-Version", "1"}, {"TT-Ticket-Guard-Iteration-Version", "0"}};
}
Params qr_params(const TikTokStudioAccountCredentials& account, const QString& token = {})
{
    Params params{{"next", "https://www.tiktok.com"}, {"device_id", account.device_id}, {"aid", "8311"},
        {"account_sdk_source", "web"}, {"sdk_version", "2.1.9"}, {"verifyFp", "verify_" + account.device_id}};
    if (!token.isEmpty()) params += {{"token", token}, {"multi_login", "1"}};
    return passport_signed(params);
}
QString qr_status(const QJsonObject& data)
{
    for (const char* key : {"status", "qr_status", "state"}) {
        const auto value = data.value(key).toVariant().toString().trimmed().toLower();
        if (!value.isEmpty()) return value;
    }
    return {};
}
bool has_login_cookie(const QByteArray& jar)
{
    for (const char* key : {"sessionid", "sessionid_ss", "sid_tt"})
        if (!tiktok_cookie_value(jar, key).isEmpty()) return true;
    return false;
}
}

TikTokQrLogin begin_tiktok_qr_login(TikTokStudioAccountCredentials account)
{
    TikTokQrLogin login;
    // QR login uses the LIVE Studio passport flow for both streaming clients.
    // Keep Android's device profile separate when these cookies are imported.
    account.mobile = false;
    account.cookie_jar.clear();
    account.priority_region.clear(); account.store_region.clear(); account.live_webcast_host.clear(); account.region_checked = false;
    login.account = account;
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) { login.error = "Could not initialize TikTok networking."; return login; }
    HostedSigningServiceConfig signer;
    signer.base_url = HostedSigningServiceConfig::resolve_url(account.signer_api_url);
    signer.api_key = account.rapidapi_key;
    signer.api_key_header = account.signer_api_key_header;
    if (!signer.valid()) { login.error = "Enter a valid signer URL and API key before signing in."; return login; }
    CurlSession session;
    if (!account.has_device()) {
        login.error = register_device(session, &account);
        login.account = account;
        if (!login.error.isEmpty()) return login;
    }
    const auto params = qr_params(account);
    for (const auto& host : api_hosts(account)) {
        if (tiktok_cancel_requested()) break;
        const auto response = signed_request(session, account, "GET", "https://" + host + "/passport/web/get_qrcode/",
            params, {}, "application/x-www-form-urlencoded", qr_headers(), 12000);
        update_session_cookies(session, &account);
        const auto error = response.error.isEmpty() ? webcast_error(response.object, "TikTok QR login") : response.error;
        if (!error.isEmpty()) {
            if (login.error.isEmpty()) login.error = error;
            if (!response.retryable) break;
            continue;
        }
        const auto data = response.object.value("data").toObject();
        const auto token = data.value("token").toString();
        const auto originalUrl = data.value("qrcode_index_url").toString();
        const auto secret = random_text(8, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        const auto boundUrl = bind_tiktok_qr_client_secret(originalUrl, secret);
        QByteArray png;
        // Do not expect a secret if the URL could not actually be bound.
        const bool bound = !boundUrl.isEmpty() && boundUrl != originalUrl;
        if (bound) png = render_tiktok_qr_png(boundUrl);
        const bool rendered = !png.isEmpty();
        if (!rendered) {
            auto encoded = data.value("qrcode").toString().toLatin1();
            if (encoded.startsWith("data:")) encoded = encoded.mid(encoded.indexOf(',') + 1);
            png = QByteArray::fromBase64(encoded);
        }
        if (token.isEmpty() || png.isEmpty()) { login.error = "TikTok did not return a usable QR code."; continue; }
        login.account = account; login.token = token; login.host = host;
        login.client_secret = rendered ? secret : QString(); login.png = png; login.error.clear();
        return login;
    }
    login.account = account;
    if (login.error.isEmpty()) login.error = tiktok_cancel_requested() ? "TikTok login cancelled." : "TikTok QR login could not be started.";
    return login;
}

TikTokQrLogin poll_tiktok_qr_login(TikTokQrLogin login)
{
    login.error.clear();
    login.retryable = false;
    if (tiktok_cancel_requested() || login.state == TikTokQrState::Confirmed || login.state == TikTokQrState::Expired ||
        login.state == TikTokQrState::Refused || login.state == TikTokQrState::Error) return login;
    if (login.token.isEmpty()) { login.error = "Generate a new QR code to sign in."; return login; }
    auto& account = login.account;
    auto hosts = QStringList{login.host}; hosts += api_hosts(account); hosts.removeAll(QString()); hosts.removeDuplicates();
    const auto params = qr_params(account, login.token);
    QJsonObject best;
    int bestRank = -1;
    for (const auto& host : hosts) {
        if (tiktok_cancel_requested()) return login;
        // A wrong-secret response must not contaminate a later IDC's cookie
        // jar, even if that response includes Set-Cookie headers.
        CurlSession session(account.cookie_jar);
        const auto response = signed_request(session, account, "GET", "https://" + host + "/passport/web/check_qrconnect/",
            params, {}, "application/x-www-form-urlencoded", qr_headers(), 12000);
        const auto error = response.error.isEmpty() ? webcast_error(response.object, "TikTok QR login") : response.error;
        if (!error.isEmpty()) {
            if (login.error.isEmpty()) login.error = error;
            login.retryable = login.retryable || response.transient;
            if (!response.retryable) {
                // Changing TikTok regions cannot repair the shared signer.
                // Keep an earlier valid reply, or let the UI retry after a delay.
                if (response.transient) break;
                login.error = error; login.retryable = false;
                return login;
            }
            continue;
        }
        const auto data = response.object.value("data").toObject();
        const auto status = qr_status(data);
        const bool matches = !login.client_secret.isEmpty() && data.value("client_secret").toString() == login.client_secret;
        if (status == "confirmed" && (login.client_secret.isEmpty() || matches)) {
            update_session_cookies(session, &account);
            login.host = host;
            // A confirmation from another IDC can lack our login cookies.
            // Never export it as a successful login until the session exists.
            if (!has_login_cookie(account.cookie_jar)) { login.error = "TikTok confirmed the code but did not return login cookies. Generate a new code and try again."; login.retryable = false; return login; }
            account.user_id = tiktok_studio_account_user_id(data);
            account.username = data.value("username").toString();
            login.state = TikTokQrState::Confirmed; login.error.clear(); login.retryable = false;
            return login;
        }
        // LIVE Studio prefers a response bound to this code's client secret,
        // then scanned, terminal and new states in that order. A stale 'new'
        // response from another region must not hide expiry indefinitely.
        const int rank = (matches ? 10 : 0) + (status == "scanned" ? 4 :
            status == "expired" || status == "timeout" || status == "refuse" || status == "refused" || status == "error" ? 3 :
            status == "new" ? 2 : 0);
        if (!data.isEmpty() && rank > bestRank) { best = data; bestRank = rank; }
    }
    // Do not import cookies from unconfirmed/wrong-secret IDC replies.
    if (!best.isEmpty()) {
        login.error.clear(); login.retryable = false;
        const auto status = qr_status(best);
        login.state = status == "scanned" ? TikTokQrState::Scanned :
            status == "expired" || status == "timeout" ? TikTokQrState::Expired :
            status == "refuse" || status == "refused" ? TikTokQrState::Refused :
            status == "error" ? TikTokQrState::Error : TikTokQrState::Waiting;
    }
    if (best.isEmpty() && login.error.isEmpty()) login.error = "TikTok did not return a QR login status. Generate a new code and try again.";
    return login;
}

QString save_tiktok_login_cookies(const QByteArray& jar, const QString& directory, QString* error, const QString& username)
{
    error->clear();
    QByteArray filtered;
    QJsonArray cookies;
    for (const auto& line : jar.split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() != 7) continue;
        auto domain = fields[0]; if (domain.startsWith("#HttpOnly_")) domain.remove(0, 10);
        if (!is_tiktok_session_host(QString::fromUtf8(domain.startsWith('.') ? domain.mid(1) : domain))) continue;
        filtered += line + '\n';
        const auto expires = fields[4].toLongLong();
        cookies.append(QJsonObject{{"name", QString::fromUtf8(fields[5])}, {"value", QString::fromUtf8(fields[6])},
            {"domain", QString::fromUtf8(domain)}, {"path", QString::fromUtf8(fields[2])},
            {"secure", fields[3] == "TRUE"}, {"httpOnly", fields[0].startsWith("#HttpOnly_")},
            {"hostOnly", fields[1] != "TRUE"}, {"session", expires <= 0}, {"expires", expires > 0 ? expires : qint64(-1)}});
    }
    if (!has_login_cookie(filtered)) { *error = "TikTok did not return a login session to save."; return {}; }
    if (directory.isEmpty() || !QDir().mkpath(directory)) { *error = "Could not create the TikTok cookie directory."; return {}; }
    auto name = username.trimmed();
    if (name.startsWith('@')) name.remove(0, 1);
    name = name.left(100);
    for (auto& c : name) if (!c.isLetterOrNumber() && c != '.' && c != '_' && c != '-') c = '_';
    if (name.isEmpty()) name = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto base = QDir(directory).filePath("cookies_" + name);
    QTemporaryFile file(QDir(directory).filePath(".cookies-XXXXXX.tmp"));
    const auto bytes = QJsonDocument(cookies).toJson(QJsonDocument::Indented);
    if (!file.open()) { *error = "Could not save the TikTok cookie file: " + file.errorString(); return {}; }
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (file.write(bytes) != bytes.size() || !file.flush()) { *error = "Could not save the TikTok cookie file: " + file.errorString(); return {}; }
    file.close();
    auto path = base + ".json";
    // QTemporaryFile::rename refuses to overwrite a destination, including a file
    // created by another login dialog after our existence check.
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (!QFile::exists(path) && file.rename(path)) { file.setAutoRemove(false); return path; }
        if (!QFile::exists(path)) { *error = "Could not save the TikTok cookie file: " + file.errorString(); return {}; }
        path = base + '_' + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".json";
    }
    *error = "Could not choose a unique TikTok cookie filename.";
    return {};
}
