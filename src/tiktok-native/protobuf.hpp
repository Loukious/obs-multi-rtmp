#pragma once

#include <QByteArrayView>
#include <QList>
#include <QString>
#include <optional>

namespace tiktok_protobuf {
struct Field {
    quint64 number, integer = 0;
    QByteArrayView bytes;
};

inline std::optional<quint64> ReadVarint(QByteArrayView data, qsizetype& pos)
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

}
