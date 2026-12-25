// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#include "tiktok_request_signer.hpp"
#include "client_versions.hpp"

#include "localization.hpp"
#include "request_cancellation.hpp"
#include "http_fixture.hpp"
#include "http_retry.hpp"
#include "rapidapi_quota.hpp"
#include "api_error.hpp"

#include <atomic>
#include <curl/curl.h>

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QHash>
#include <QJsonObject>
#include <QUrl>

#include <initializer_list>
#include <limits>

namespace {

constexpr qsizetype response_limit = 1024 * 1024;

struct HttpResult {
	long status = 0;
	QByteArray body;
	QHash<QByteArray, QByteArray> headers;
	QString error;
	bool overflow = false;
};

size_t append_header(char *data, size_t size, size_t count, void *user_data)
{
	auto *result = static_cast<HttpResult *>(user_data);
	if (!result || (count != 0 && size > std::numeric_limits<size_t>::max() / count))
		return 0;
	const size_t bytes = size * count;
	const QByteArray line(data, static_cast<qsizetype>(bytes));
	const int separator = line.indexOf(':');
	if (separator > 0) {
		const QByteArray name = line.left(separator).trimmed().toLower();
		const QByteArray value = line.mid(separator + 1).trimmed();
		if (!name.isEmpty() && value.size() <= 4096)
			result->headers.insert(name, value);
	}
	return bytes;
}

size_t append_response(char *data, size_t size, size_t count, void *user_data)
{
	auto *result = static_cast<HttpResult *>(user_data);
	const size_t bytes = size * count;
	if (bytes > static_cast<size_t>(response_limit) ||
		result->body.size() > response_limit - static_cast<qsizetype>(bytes)) {
		result->overflow = true;
		return 0;
	}
	result->body.append(data, static_cast<qsizetype>(bytes));
	return bytes;
}

QString response_message(const QJsonObject &object)
{
    return tiktok_api_message(object);
}

QString rapidapi_rejection_message(long http_status, const QString &detail)
{
	const QString normalized = detail.trimmed().toCaseFolded();
	// RapidAPI normally reports a missing, malformed, or revoked key as 401.
	// Some gateways use 403 for the same key problem, while others use it for a
	// missing subscription. Prefer an explicit response message over status.
	const bool mentions_key = normalized.contains(QStringLiteral("api key")) ||
		normalized.contains(QStringLiteral("x-rapidapi-key")) ||
		normalized.contains(QStringLiteral("unauthorized")) ||
		normalized.contains(QStringLiteral("invalid key"));
	const bool mentions_subscription = normalized.contains(QStringLiteral("subscribe")) ||
		normalized.contains(QStringLiteral("subscription")) ||
		normalized.contains(QStringLiteral("not subscribed"));

	if (http_status == 401 || (http_status == 403 && mentions_key)) {
		return translated_or("Provider.TikTokStudio.RapidApi.InvalidKey", QStringLiteral(
			"RapidAPI rejected your API key. Check that you copied the full active key and try again."));
	}
	if (http_status == 403 || mentions_subscription) {
		return translated_or("Provider.TikTokStudio.RapidApi.Subscription", QStringLiteral(
			"RapidAPI denied access to this signer. Check your API key and confirm that its subscription is active."));
	}
	if (http_status == 429 || normalized.contains(QStringLiteral("too many request")) ||
		normalized.contains(QStringLiteral("rate limit"))) {
		return translated_or("Provider.TikTokStudio.RapidApi.RateLimited", QStringLiteral(
			"RapidAPI reported a request limit (HTTP 429). This does not automatically mean that your API key is invalid. Check your RapidAPI dashboard for usage, subscription, and that your API key was entered correctly."));
	}
	return detail.isEmpty()
		? QStringLiteral("RapidAPI rejected the request-signing request (HTTP %1).").arg(http_status)
		: QStringLiteral("RapidAPI rejected the request-signing request: %1").arg(detail);
}

QByteArray header_value(const QJsonObject &object, const QString &name)
{
	QJsonValue value = object.value(name);
	if (value.isUndefined())
		value = object.value(name.toUpper());
	return value.toVariant().toString().trimmed().toUtf8();
}

// An opened SDK response carries the parsed seed/token instead of signatures, and dsign returns a body.
bool opened_exchange(const TikTokRequestSignatureInput &input)
{
	return input.sdk_exchange.contains(QStringLiteral("response_base64")) ||
		input.sdk_exchange.value(QStringLiteral("exchange")).toString() == QStringLiteral("dsign");
}

// One request's /signatures payload (also a /signatures/batch item).
QJsonObject request_payload(const TikTokRequestSignatureInput &input)
{
	QJsonObject payload{
		{QStringLiteral("timestamp"), input.timestamp_seconds},
		{QStringLiteral("aid"), input.aid},
		{QStringLiteral("device_id"), input.device_id},
		{QStringLiteral("license_id"), 1877999593},
		// The mobile URL already contains the complete query. The signer appends any separate params.
		{QStringLiteral("params"), input.mobile ? QStringLiteral("") : QString::fromUtf8(input.encoded_query)},
		{QStringLiteral("stub"), QString::fromLatin1(input.body_stub)},
	};
	if (!input.mobile) {
		// LIVE Studio's security SDK numbers the requests it signs from 1 at each start.
		static std::atomic<quint32> request_count{0};
		payload.insert("request_count", static_cast<qint64>(++request_count));
		if (!input.app_version.isEmpty()) payload.insert("app_version", input.app_version);
	}
	if (input.mobile) {
		payload.insert("implementation", input.mobile_implementation);
		if (!input.sdk_context.isEmpty()) payload.insert("sdk_context", input.sdk_context);
		if (!input.sdk_exchange.isEmpty()) payload.insert("sdk_exchange", input.sdk_exchange);
		payload.insert("url", input.url);
		payload.insert("headers", input.headers);
		// The signer hashes an explicitly empty body, but a bodyless GET has no body to hash.
		payload.insert("body_base64", input.body.isNull() ? QJsonValue(QJsonValue::Null) : QJsonValue(QString::fromLatin1(input.body.toBase64())));
		payload.insert("install_id", input.install_id);
	}
	return payload;
}

} // namespace

TikTokRequestSignatureHeaders RapidApiRequestSigner::fetch(const HostedSigningServiceConfig &service,
	const TikTokRequestSignatureInput &input)
{
	TikTokRequestSignatureHeaders signatures;
	if (tiktok_cancel_requested()) { signatures.error = "TikTok request cancelled."; return signatures; }
	if (!service.valid()) {
		signatures.error = QStringLiteral("A valid signer URL and API key are required.");
		return signatures;
	}
	if (input.timestamp_seconds <= 0 || input.encoded_query.size() > 128 * 1024 ||
		input.body_stub.size() > 256) {
		signatures.error = QStringLiteral("The TikTok request-signing input is invalid.");
		return signatures;
	}

	QUrl endpoint = service.base_url;
	QString path = endpoint.path();
	if (!path.endsWith(QLatin1Char('/')))
		path += QLatin1Char('/');
	endpoint.setPath(path + QStringLiteral("signatures"));
	const QByteArray body = QJsonDocument(request_payload(input)).toJson(QJsonDocument::Compact);

#ifdef TIKTOK_NATIVE_TESTING
	const auto mock = fixture_request("POST", endpoint, {{service.effective_api_key_header(), service.api_key.trimmed().toUtf8()}}, body);
	signatures = parse_response(mock.body, mock.status);
	if (opened_exchange(input) && signatures.error == QStringLiteral("RapidAPI returned incomplete TikTok request signatures."))
		signatures.error.clear();
	signatures.quota = RecordRapidApiQuota(service, mock.headers);
	if (mock.curl_code != CURLE_OK || !mock.error.isEmpty()) {
		signatures.error = QStringLiteral("The RapidAPI request signer could not be reached: %1")
			.arg(mock.error.isEmpty() ? QString::fromLatin1(curl_easy_strerror(mock.curl_code)) : mock.error);
		signatures.transient = tiktok_transient_transport_error(mock.curl_code);
	}
	if (input.mobile && signatures.error.isEmpty() && signatures.x_gorgon.isEmpty() && !opened_exchange(input))
        signatures.error = "RapidAPI did not return the X-Gorgon signature required for mobile LIVE.";
	return signatures;
#endif

	HttpResult result;
	CURL *handle = curl_easy_init();
	if (!handle) {
		signatures.error = QStringLiteral("libcurl could not create a RapidAPI request.");
		return signatures;
	}
	curl_slist *headers = nullptr;
	const QByteArray host = endpoint.host().toUtf8();
	const QByteArray rapidapi_key = service.api_key.trimmed().toUtf8();
	const QByteArray key_header = service.effective_api_key_header();
	headers = curl_slist_append(headers, "Accept: application/json");
	headers = curl_slist_append(headers, "Content-Type: application/json");
	if (!rapidapi_key.isEmpty()) {
		headers = curl_slist_append(headers, (key_header + ": " + rapidapi_key).constData());
		if (HostedSigningServiceConfig::is_rapidapi_host(endpoint.host()) ||
			key_header.compare("X-RapidAPI-Key", Qt::CaseInsensitive) == 0) {
			headers = curl_slist_append(headers, (QByteArray("X-RapidAPI-Host: ") + host).constData());
		}
	}
	const QByteArray encoded_url = endpoint.toEncoded();
	curl_easy_setopt(handle, CURLOPT_URL, encoded_url.constData());
	curl_easy_setopt(handle, CURLOPT_POST, 1L);
	curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body.constData());
	curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
	curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(handle, CURLOPT_USERAGENT, "TikTokLiveOBS/0.1");
	curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
	curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 20000L);
	curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append_response);
	curl_easy_setopt(handle, CURLOPT_WRITEDATA, &result);
	curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, append_header);
	curl_easy_setopt(handle, CURLOPT_HEADERDATA, &result);
	set_tiktok_request_cancellation(handle);
	const CURLcode code = curl_easy_perform(handle);
	if (code != CURLE_OK)
		result.error = result.overflow ? QStringLiteral("RapidAPI returned an oversized response.")
			: QString::fromLatin1(curl_easy_strerror(code));
	curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result.status);
	curl_slist_free_all(headers);
	curl_easy_cleanup(handle);
	const auto quota = RecordRapidApiQuota(service, result.headers);
	if (!result.error.isEmpty()) {
		signatures.quota = quota;
		signatures.transient = tiktok_transient_transport_error(code);
		signatures.error = QStringLiteral("The RapidAPI request signer could not be reached: %1")
			.arg(result.error);
		return signatures;
	}
	signatures = parse_response(result.body, result.status);
	if (opened_exchange(input) && signatures.error == QStringLiteral("RapidAPI returned incomplete TikTok request signatures."))
		signatures.error.clear();
	if (input.mobile && signatures.error.isEmpty() && signatures.x_gorgon.isEmpty() && !opened_exchange(input))
		signatures.error = QStringLiteral("RapidAPI did not return the X-Gorgon signature required for mobile LIVE.");
	signatures.quota = quota;
	if (!signatures.error.isEmpty() && !service.api_key.trimmed().isEmpty())
		signatures.error.replace(service.api_key.trimmed(), QStringLiteral("<redacted>"), Qt::CaseSensitive);
	return signatures;
}

QList<TikTokRequestSignatureHeaders> RapidApiRequestSigner::fetch_many(const HostedSigningServiceConfig &service,
	const QList<TikTokRequestSignatureInput> &inputs)
{
	const auto failed = [&](const QString &error, bool transient = false, const RapidApiQuota &quota = {}) {
		TikTokRequestSignatureHeaders failure;
		failure.error = error;
		failure.transient = transient;
		failure.quota = quota;
		return QList<TikTokRequestSignatureHeaders>(inputs.size(), failure);
	};
	if (tiktok_cancel_requested()) return failed(QStringLiteral("TikTok request cancelled."));
	if (!service.valid()) return failed(QStringLiteral("A valid signer URL and API key are required."));
	if (inputs.isEmpty() || inputs.size() > 32) return failed(QStringLiteral("The TikTok request-signing input is invalid."));
	QJsonArray items;
	for (qsizetype index = 0; index < inputs.size(); ++index) {
		const auto &input = inputs.at(index);
		if (!input.mobile || input.timestamp_seconds <= 0 || input.encoded_query.size() > 128 * 1024 || input.body_stub.size() > 256)
			return failed(QStringLiteral("The TikTok request-signing input is invalid."));
		QJsonObject item = request_payload(input);
		item.insert(QStringLiteral("id"), QString::number(index));
		items.append(item);
	}
	QUrl endpoint = service.base_url;
	QString path = endpoint.path();
	if (!path.endsWith(QLatin1Char('/')))
		path += QLatin1Char('/');
	endpoint.setPath(path + QStringLiteral("signatures/batch"));
	const QByteArray body = QJsonDocument(QJsonObject{{QStringLiteral("implementation"), inputs.first().mobile_implementation},
		{QStringLiteral("items"), items}}).toJson(QJsonDocument::Compact);
	QByteArray response_body;
	long status = 0;
	RapidApiQuota quota;
#ifdef TIKTOK_NATIVE_TESTING
	const auto mock = fixture_request("POST", endpoint, {{service.effective_api_key_header(), service.api_key.trimmed().toUtf8()}}, body);
	quota = RecordRapidApiQuota(service, mock.headers);
	if (mock.curl_code != CURLE_OK || !mock.error.isEmpty())
		return failed(QStringLiteral("The RapidAPI request signer could not be reached."), tiktok_transient_transport_error(mock.curl_code), quota);
	response_body = mock.body;
	status = mock.status;
#else
	HttpResult result;
	CURL *handle = curl_easy_init();
	if (!handle) return failed(QStringLiteral("libcurl could not create a RapidAPI request."));
	curl_slist *headers = nullptr;
	const QByteArray host = endpoint.host().toUtf8();
	const QByteArray rapidapi_key = service.api_key.trimmed().toUtf8();
	const QByteArray key_header = service.effective_api_key_header();
	headers = curl_slist_append(headers, "Accept: application/json");
	headers = curl_slist_append(headers, "Content-Type: application/json");
	if (!rapidapi_key.isEmpty()) {
		headers = curl_slist_append(headers, (key_header + ": " + rapidapi_key).constData());
		if (HostedSigningServiceConfig::is_rapidapi_host(endpoint.host()) ||
			key_header.compare("X-RapidAPI-Key", Qt::CaseInsensitive) == 0)
			headers = curl_slist_append(headers, (QByteArray("X-RapidAPI-Host: ") + host).constData());
	}
	const QByteArray encoded_url = endpoint.toEncoded();
	curl_easy_setopt(handle, CURLOPT_URL, encoded_url.constData());
	curl_easy_setopt(handle, CURLOPT_POST, 1L);
	curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body.constData());
	curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
	curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(handle, CURLOPT_USERAGENT, "TikTokLiveOBS/0.1");
	curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
	curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 20000L);
	curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append_response);
	curl_easy_setopt(handle, CURLOPT_WRITEDATA, &result);
	curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, append_header);
	curl_easy_setopt(handle, CURLOPT_HEADERDATA, &result);
	set_tiktok_request_cancellation(handle);
	const CURLcode code = curl_easy_perform(handle);
	if (code != CURLE_OK)
		result.error = result.overflow ? QStringLiteral("RapidAPI returned an oversized response.")
			: QString::fromLatin1(curl_easy_strerror(code));
	curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result.status);
	curl_slist_free_all(headers);
	curl_easy_cleanup(handle);
	quota = RecordRapidApiQuota(service, result.headers);
	if (!result.error.isEmpty())
		return failed(QStringLiteral("The RapidAPI request signer could not be reached: %1").arg(result.error),
			tiktok_transient_transport_error(code), quota);
	response_body = result.body;
	status = result.status;
#endif
	const QJsonObject root = QJsonDocument::fromJson(response_body).object();
	const QJsonArray signatures = root.value(QStringLiteral("signatures")).toArray();
	if (status < 200 || status >= 300 || signatures.size() != inputs.size()) {
		TikTokRequestSignatureHeaders parsed = parse_response(response_body, status);
		QString error = parsed.error.isEmpty() ? QStringLiteral("RapidAPI returned an invalid signature batch.") : parsed.error;
		if (!service.api_key.trimmed().isEmpty()) error.replace(service.api_key.trimmed(), QStringLiteral("<redacted>"), Qt::CaseSensitive);
		return failed(error, parsed.transient || tiktok_transient_http_status(status), quota);
	}
	QList<TikTokRequestSignatureHeaders> out;
	for (const auto &value : signatures) {
		TikTokRequestSignatureHeaders signature = parse_response(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact), 200);
		if (signature.error.isEmpty() && signature.x_gorgon.isEmpty())
			signature.error = QStringLiteral("RapidAPI did not return the X-Gorgon signature required for mobile LIVE.");
		signature.quota = quota;
		out.append(signature);
	}
	return out;
}

TikTokWebSocketSignatures RapidApiRequestSigner::fetch_websocket(const HostedSigningServiceConfig &service,
	const QList<TikTokWebSocketSignatureItem> &items)
{
	TikTokWebSocketSignatures signatures;
	if (tiktok_cancel_requested()) { signatures.error = "TikTok request cancelled."; return signatures; }
	if (!service.valid()) {
		signatures.error = QStringLiteral("A valid signer URL and API key are required.");
		return signatures;
	}
	if (items.isEmpty() || items.size() > 32) {
		signatures.error = QStringLiteral("The TikTok websocket-signing input is invalid.");
		return signatures;
	}
	QUrl endpoint = service.base_url;
	QString path = endpoint.path();
	if (!path.endsWith(QLatin1Char('/')))
		path += QLatin1Char('/');
	endpoint.setPath(path + QStringLiteral("signatures/batch"));
	QJsonArray list;
	for (const auto &item : items) {
		QJsonObject entry{{QStringLiteral("id"), item.id}, {QStringLiteral("url"), item.url},
			{QStringLiteral("timestamp"), item.timestamp_seconds}};
		if (item.has_body) entry.insert(QStringLiteral("body_base64"), QString::fromLatin1(item.body.toBase64()));
		list.append(entry);
	}
	const QByteArray body = QJsonDocument(QJsonObject{{QStringLiteral("implementation"), QStringLiteral("mobile")},
		{QStringLiteral("items"), list}}).toJson(QJsonDocument::Compact);
#ifdef TIKTOK_NATIVE_TESTING
	const auto mock = fixture_request("POST", endpoint, {{service.effective_api_key_header(), service.api_key.trimmed().toUtf8()}}, body);
	signatures = parse_websocket_response(mock.body, mock.status, items);
	signatures.quota = RecordRapidApiQuota(service, mock.headers);
	if (mock.curl_code != CURLE_OK || !mock.error.isEmpty()) {
		signatures.cylons.clear();
		signatures.error = QStringLiteral("The RapidAPI request signer could not be reached.");
		signatures.transient = tiktok_transient_transport_error(mock.curl_code);
	}
	return signatures;
#endif
	HttpResult result;
	CURL *handle = curl_easy_init();
	if (!handle) {
		signatures.error = QStringLiteral("libcurl could not create a RapidAPI request.");
		return signatures;
	}
	curl_slist *headers = nullptr;
	const QByteArray host = endpoint.host().toUtf8();
	const QByteArray rapidapi_key = service.api_key.trimmed().toUtf8();
	const QByteArray key_header = service.effective_api_key_header();
	headers = curl_slist_append(headers, "Accept: application/json");
	headers = curl_slist_append(headers, "Content-Type: application/json");
	if (!rapidapi_key.isEmpty()) {
		headers = curl_slist_append(headers, (key_header + ": " + rapidapi_key).constData());
		if (HostedSigningServiceConfig::is_rapidapi_host(endpoint.host()) ||
			key_header.compare("X-RapidAPI-Key", Qt::CaseInsensitive) == 0)
			headers = curl_slist_append(headers, (QByteArray("X-RapidAPI-Host: ") + host).constData());
	}
	const QByteArray encoded_url = endpoint.toEncoded();
	curl_easy_setopt(handle, CURLOPT_URL, encoded_url.constData());
	curl_easy_setopt(handle, CURLOPT_POST, 1L);
	curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body.constData());
	curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
	curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(handle, CURLOPT_USERAGENT, "TikTokLiveOBS/0.1");
	curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
	curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 20000L);
	curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append_response);
	curl_easy_setopt(handle, CURLOPT_WRITEDATA, &result);
	curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, append_header);
	curl_easy_setopt(handle, CURLOPT_HEADERDATA, &result);
	set_tiktok_request_cancellation(handle);
	const CURLcode code = curl_easy_perform(handle);
	if (code != CURLE_OK)
		result.error = result.overflow ? QStringLiteral("RapidAPI returned an oversized response.")
			: QString::fromLatin1(curl_easy_strerror(code));
	curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result.status);
	curl_slist_free_all(headers);
	curl_easy_cleanup(handle);
	const auto quota = RecordRapidApiQuota(service, result.headers);
	if (!result.error.isEmpty()) {
		signatures.quota = quota;
		signatures.transient = tiktok_transient_transport_error(code);
		signatures.error = QStringLiteral("The RapidAPI request signer could not be reached: %1").arg(result.error);
		return signatures;
	}
	signatures = parse_websocket_response(result.body, result.status, items);
	signatures.quota = quota;
	if (!signatures.error.isEmpty() && !service.api_key.trimmed().isEmpty())
		signatures.error.replace(service.api_key.trimmed(), QStringLiteral("<redacted>"), Qt::CaseSensitive);
	return signatures;
}

TikTokWebSocketSignatures RapidApiRequestSigner::parse_websocket_response(const QByteArray &body, long http_status,
	const QList<TikTokWebSocketSignatureItem> &items)
{
	TikTokWebSocketSignatures signatures;
	signatures.transient = tiktok_transient_http_status(http_status);
	const QJsonDocument document = QJsonDocument::fromJson(body);
	if (!document.isObject()) {
		signatures.error = QStringLiteral("RapidAPI returned an invalid request-signing response.");
		return signatures;
	}
	const QJsonObject root = document.object();
	const QJsonValue success = root.value(QStringLiteral("success"));
	if (http_status < 200 || http_status >= 300 || (!success.isUndefined() && !success.toBool())) {
		const QString detail = response_message(root);
		signatures.error = rapidapi_rejection_message(http_status, detail);
		if (!detail.isEmpty() && !signatures.error.contains(detail)) signatures.error += "\n" + detail;
		return signatures;
	}
	tiktok_record_client_versions(root.value(QStringLiteral("client_versions")));
	for (const auto &value : root.value(QStringLiteral("signatures")).toArray()) {
		const QJsonObject item = value.toObject();
		const QByteArray cylons = header_value(item.value(QStringLiteral("headers")).toObject(), QStringLiteral("x-cylons"));
		if (!cylons.isEmpty()) signatures.cylons.insert(item.value(QStringLiteral("id")).toString(), cylons);
	}
	for (const auto &item : items) {
		if (!signatures.cylons.contains(item.id)) {
			signatures.cylons.clear();
			signatures.error = QStringLiteral("RapidAPI did not return the X-Cylons signature required for the Android LIVE socket.");
			break;
		}
	}
	return signatures;
}

TikTokRequestSignatureHeaders RapidApiRequestSigner::parse_response(const QByteArray &body,
	long http_status)
{
	TikTokRequestSignatureHeaders signatures;
	signatures.transient = tiktok_transient_http_status(http_status);
	const QJsonDocument document = QJsonDocument::fromJson(body);
	if (!document.isObject()) {
		signatures.error = QStringLiteral("RapidAPI returned an invalid request-signing response.");
		return signatures;
	}
	const QJsonObject root = document.object();
	const QJsonValue success = root.value(QStringLiteral("success"));
	if (http_status < 200 || http_status >= 300 ||
		(!success.isUndefined() && !success.toBool())) {
		const QString detail = response_message(root);
		signatures.error = rapidapi_rejection_message(http_status, detail);
        if (!detail.isEmpty() && !signatures.error.contains(detail)) signatures.error += "\n" + detail;
		return signatures;
	}
	// Follow the app release the API signs for (see client_versions.hpp).
	tiktok_record_client_versions(root.value(QStringLiteral("client_versions")));
	signatures.response = root;
	const QJsonObject headers = root.value(QStringLiteral("headers")).isObject()
		? root.value(QStringLiteral("headers")).toObject() : root;
	signatures.x_khronos = header_value(headers, QStringLiteral("x-khronos"));
	signatures.x_ladon = header_value(headers, QStringLiteral("x-ladon"));
	signatures.x_argus = header_value(headers, QStringLiteral("x-argus"));
	signatures.x_gorgon = header_value(headers, QStringLiteral("x-gorgon"));
	if (!signatures.valid())
		signatures.error = QStringLiteral("RapidAPI returned incomplete TikTok request signatures.");
	return signatures;
}
