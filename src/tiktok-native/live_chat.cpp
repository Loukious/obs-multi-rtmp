#include "live_chat.hpp"
#include <array>
#include <optional>
#include <zlib.h>

namespace {
struct Field {
    quint64 number, integer = 0;
    QByteArrayView bytes;
};

std::optional<quint64> ReadVarint(QByteArrayView data, qsizetype& pos)
{
    quint64 value = 0;
    for (unsigned shift = 0; shift <= 63 && pos < data.size(); shift += 7) {
        const auto byte = static_cast<unsigned char>(data[pos++]);
        if (shift == 63 && byte > 1)
            return {};
        value |= quint64(byte & 127) << shift;
        if (!(byte & 128))
            return value;
    }
    return {};
}

class Message {
public:
    QList<Field> fields;

    static std::optional<Message> Read(QByteArrayView data)
    {
        Message message;
        for (qsizetype pos = 0; pos < data.size();) {
            const auto tag = ReadVarint(data, pos);
            if (!tag || (*tag >> 3) == 0 || (*tag >> 3) > 0x1fffffff || message.fields.size() >= 16384)
                return {};
            Field field{*tag >> 3};
            switch (*tag & 7) {
            case 0: {
                const auto integer = ReadVarint(data, pos);
                if (!integer) return {};
                field.integer = *integer;
                message.fields.push_back(field);
                break;
            }
            case 2: {
                const auto length = ReadVarint(data, pos);
                if (!length || *length > quint64(data.size() - pos)) return {};
                field.bytes = data.sliced(pos, qsizetype(*length));
                pos += qsizetype(*length);
                message.fields.push_back(field);
                break;
            }
            case 1:
            case 5: {
                const qsizetype length = (*tag & 7) == 1 ? 8 : 4;
                if (length > data.size() - pos) return {};
                pos += length;
                break;
            }
            default:
                return {};
            }
        }
        return message;
    }

    Field Get(quint64 number) const
    {
        for (auto it = fields.crbegin(); it != fields.crend(); ++it)
            if (it->number == number) return *it;
        return {};
    }

    QString Text(quint64 number, qsizetype limit) const
    {
        const auto bytes = Get(number).bytes;
        return QString::fromUtf8(bytes.first(qMin(limit, bytes.size())));
    }
};

QString Id(quint64 number)
{
    return number ? QString::number(number) : QString();
}

void AppendVarint(QByteArray& bytes, quint64 value)
{
    for (; value > 127; value >>= 7) bytes.append(char((value & 127) | 128));
    bytes.append(char(value));
}

void AppendBytes(QByteArray& bytes, int field, QByteArrayView value)
{
    AppendVarint(bytes, (field << 3) | 2);
    AppendVarint(bytes, value.size());
    bytes.append(value.data(), value.size());
}

std::optional<QByteArray> InflateChatPacket(QByteArrayView data)
{
    z_stream stream{};
    if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK) return {};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    stream.avail_in = static_cast<uInt>(data.size());
    QByteArray output;
    std::array<char, 16384> buffer;
    int result;
    do {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        result = inflate(&stream, Z_NO_FLUSH);
        const auto written = qsizetype(buffer.size() - stream.avail_out);
        if (written > TikTokChatPacketLimit - output.size()) { result = Z_DATA_ERROR; break; }
        output.append(buffer.data(), written);
    } while (result == Z_OK);
    inflateEnd(&stream);
    if (result != Z_STREAM_END) return {};
    return output;
}

std::optional<TikTokChatMessage> DecodeEvent(QByteArrayView data)
{
    const auto envelope = Message::Read(data);
    if (!envelope) return {};
    const auto method = envelope->Get(1).bytes;
    const bool gift = method == "GiftMessage" || method == "WebcastGiftMessage";
    if (!gift && method != "ChatMessage" && method != "WebcastChatMessage") return {};
    const auto payload = Message::Read(envelope->Get(2).bytes);
    if (!payload) return {};
    const auto common = Message::Read(payload->Get(1).bytes);
    const auto user = Message::Read(payload->Get(gift ? 7 : 2).bytes);
    if (!common || !user) return {};

    TikTokChatMessage event;
    event.gift = gift;
    event.id = Id(envelope->Get(3).integer);
    if (event.id.isEmpty()) event.id = Id(common->Get(2).integer);
    event.room = Id(common->Get(3).integer);
    const auto stamp = common->Get(4).integer;
    if (stamp <= 253402300799ULL) event.timestamp = qint64(stamp);
    event.name = user->Text(3, 400);
    if (event.name.isEmpty()) event.name = user->Text(38, 400);
    const auto userId = Id(user->Get(1).integer);
    if (event.name.isEmpty()) event.name = userId;
    if (!gift) {
        event.text = payload->Text(3, 4096);
        if (event.text.isEmpty()) return {};
        return event;
    }

    const auto details = Message::Read(payload->Get(15).bytes);
    if (!details) return {};
    const auto type = details->Get(11).integer;
    if (!payload->Get(9).integer && type != 2 && type != 4 && type != 22) return {};
    const auto id = Id(payload->Get(2).integer ? payload->Get(2).integer : details->Get(5).integer);
    const auto groupId = Id(payload->Get(11).integer);
    if (type == 1 && !id.isEmpty() && !userId.isEmpty() && !groupId.isEmpty())
        event.giftCombo = id + ':' + userId + ':' + groupId + ':' + QString::number(payload->Get(4).integer);
    event.text = details->Text(16, 800);
    if (event.text.isEmpty() && !id.isEmpty()) event.text = '#' + id;
    if (const auto quantity = payload->Get(5).integer; quantity > 0 && !event.text.isEmpty())
        event.text += QStringLiteral(" ×%1").arg(quantity);
    return event;
}
}

TikTokChatBatch DecodeTikTokChatBatch(QByteArrayView data)
{
    if (data.size() > TikTokChatPacketLimit) return {};
    const auto response = Message::Read(data);
    if (!response) return {};
    TikTokChatBatch batch;
    batch.valid = true;
    batch.cursor = response->Text(2, 8192);
    batch.internalExt = response->Text(5, 8192);
    batch.pushServer = response->Text(10, 8192);
    const auto interval = response->Get(8).integer;
    if (interval) batch.heartbeatMs = int(qBound<quint64>(5000, interval, 60000));
    batch.needsAck = response->Get(9).integer != 0;
    for (const auto& field : response->fields) {
        if (field.number == 1 && batch.messages.size() < 500) {
            if (auto event = DecodeEvent(field.bytes)) batch.messages.push_back(std::move(*event));
        } else if (field.number == 7) {
            const auto param = Message::Read(field.bytes);
            if (param && param->Get(1).bytes == "wrss") batch.routeToken = param->Text(2, 8192);
        }
    }
    return batch;
}

QByteArray TikTokChatHeartbeat()
{
    QByteArray frame;
    AppendBytes(frame, 7, "hb");
    return frame;
}

TikTokChatBatch DecodeTikTokChatPush(QByteArrayView data)
{
    if (data.size() > TikTokChatPacketLimit) return {};
    const auto frame = Message::Read(data);
    if (!frame) return {};
    const auto kind = frame->Get(7).bytes;
    TikTokChatBatch batch;
    batch.valid = true;
    batch.closed = kind == "close";
    if (kind != "msg") return batch;

    QString cursor;
    bool gzip = frame->Get(6).bytes == "gzip";
    for (const auto& field : frame->fields) {
        if (field.number != 5) continue;
        const auto header = Message::Read(field.bytes);
        if (!header) continue;
        const auto key = header->Get(1).bytes;
        if (key == "compress_type") gzip = gzip || header->Get(2).bytes == "gzip";
        if (key == "im_cursor") cursor = header->Text(2, 8192);
    }
    const auto payload = frame->Get(8).bytes;
    if (payload.isNull()) return {};
    if (gzip) {
        const auto expanded = InflateChatPacket(payload);
        if (!expanded) return {};
        batch = DecodeTikTokChatBatch(*expanded);
    } else {
        batch = DecodeTikTokChatBatch(payload);
    }
    if (!cursor.isEmpty()) batch.cursor = std::move(cursor);
    if (batch.valid && batch.needsAck) {
        AppendVarint(batch.ack, 2 << 3);
        AppendVarint(batch.ack, frame->Get(2).integer);
        AppendBytes(batch.ack, 7, "ack");
        AppendBytes(batch.ack, 8, batch.internalExt.toUtf8());
    }
    return batch;
}
