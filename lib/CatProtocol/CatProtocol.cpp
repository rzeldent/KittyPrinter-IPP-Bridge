#include "CatProtocol.h"

namespace catgfx
{

    const char *familyName(ProtocolFamily family)
    {
        switch (family)
        {
        case ProtocolFamily::CatGfxLegacy:
            return "catgfx-legacy";
        case ProtocolFamily::CatGfxV2:
            return "catgfx-v2";
        case ProtocolFamily::NiimbotD110:
            return "niimbot-d110";
        }
        return "unknown";
    }

    uint8_t crc8(const uint8_t *data, size_t len)
    {
        uint8_t crc = 0;
        for (size_t i = 0; i < len; ++i)
        {
            crc ^= data[i];
            for (int b = 0; b < 8; ++b)
                crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0x07) : static_cast<uint8_t>(crc << 1);
        }
        return crc;
    }

    // -----------------------------------------------------------------------
    // LegacyEncoder
    // -----------------------------------------------------------------------
    void LegacyEncoder::packet(std::vector<uint8_t> &out, uint8_t cmd, const uint8_t *data, size_t len)
    {
        out.reserve(out.size() + len + 8);
        out.push_back(0x51);
        out.push_back(0x78);
        out.push_back(cmd);
        out.push_back(0x00);
        out.push_back(static_cast<uint8_t>(len & 0xFF));
        out.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        if (len)
            out.insert(out.end(), data, data + len);
        out.push_back(crc8(data, len));
        out.push_back(0xFF);
    }

    void LegacyEncoder::beginJob(std::vector<uint8_t> &out, const PrintSettings &settings, uint16_t)
    {
        // Quality: 0x33 = 200 dpi "normal" quality.
        const uint8_t quality = 0x33;
        packet(out, CMD_QUALITY, &quality, 1);

        // Lattice start marker (fixed magic sequence used by the vendor app).
        static const uint8_t latticeStart[] = {0xAA, 0x55, 0x17, 0x38, 0x44, 0x5F, 0x5F, 0x5F, 0x44, 0x38, 0x2C};
        packet(out, CMD_LATTICE, latticeStart, sizeof(latticeStart));

        const uint8_t energy[] = {static_cast<uint8_t>(settings.energy & 0xFF),
                                  static_cast<uint8_t>(settings.energy >> 8)};
        packet(out, CMD_ENERGY, energy, sizeof(energy));

        const auto speed = settings.speed;
        packet(out, CMD_SPEED, &speed, 1);

        // Draw mode: 0x00 = image (bitmap), 0x01 = text.
        const uint8_t mode = 0x00;
        packet(out, CMD_DRAW_MODE, &mode, 1);
    }

    void LegacyEncoder::bitmapRow(std::vector<uint8_t> &out, const uint8_t *row, size_t rowBytes)
    {
        // The printer expects LSB-first bit order (bit 0 = left-most pixel).
        uint8_t native[96];
        const auto nativeBytes = width_ / 8 > sizeof(native) ? sizeof(native) : width_ / 8;
        for (size_t i = 0; i < nativeBytes; ++i)
        {
            uint8_t b = i < rowBytes ? row[i] : 0;
            b = static_cast<uint8_t>((b & 0xF0) >> 4 | (b & 0x0F) << 4);
            b = static_cast<uint8_t>((b & 0xCC) >> 2 | (b & 0x33) << 2);
            b = static_cast<uint8_t>((b & 0xAA) >> 1 | (b & 0x55) << 1);
            native[i] = b;
        }
        packet(out, CMD_PRINT_ROW, native, nativeBytes);
    }

    void LegacyEncoder::feed(std::vector<uint8_t> &out, uint16_t lines)
    {
        // The printer accepts at most 0xFF lines per packet reliably; split larger feeds.
        while (lines)
        {
            uint16_t n = lines > 0xFF ? 0xFF : lines;
            const uint8_t data[] = {static_cast<uint8_t>(n & 0xFF), static_cast<uint8_t>(n >> 8)};
            packet(out, CMD_FEED, data, sizeof(data));
            lines = static_cast<uint16_t>(lines - n);
        }
    }

    void LegacyEncoder::endJob(std::vector<uint8_t> &out)
    {
        static const uint8_t latticeEnd[] = {0xAA, 0x55, 0x17, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x17};
        packet(out, CMD_LATTICE, latticeEnd, sizeof(latticeEnd));
        requestStatus(out);
    }

    void LegacyEncoder::requestStatus(std::vector<uint8_t> &out)
    {
        const uint8_t zero = 0x00;
        packet(out, CMD_GET_STATE, &zero, 1);
    }

    FlowControl LegacyEncoder::parseNotification(const uint8_t *data, size_t len) const
    {
        // A notification can contain multiple frames; the last flow state wins.
        auto result = FlowControl::None;
        for (size_t offset = 0; len - offset >= 8;)
        {
            const uint8_t *frame = data + offset;
            if (frame[0] != 0x51 || frame[1] != 0x78)
            {
                ++offset;
                continue;
            }
            const auto payloadBytes = static_cast<size_t>(frame[4]) | (static_cast<size_t>(frame[5]) << 8);
            if (payloadBytes > len - offset - 8)
            {
                ++offset;
                continue;
            }
            const auto frameBytes = payloadBytes + 8;
            if (frame[frameBytes - 1] != 0xFF || frame[frameBytes - 2] != crc8(frame + 6, payloadBytes))
            {
                ++offset;
                continue;
            }
            if (frame[2] == CMD_FLOW_CONTROL && frame[3] == 0x01 && payloadBytes == 1)
            {
                if (frame[6] == 0x10)
                    result = FlowControl::Pause;
                else if (frame[6] == 0x00)
                    result = FlowControl::Resume;
            }
            offset += frameBytes;
        }
        return result;
    }

    // -----------------------------------------------------------------------
    // NiimbotD110Encoder
    // -----------------------------------------------------------------------
    void NiimbotD110Encoder::packet(std::vector<uint8_t> &out, uint8_t cmd, const uint8_t *data, size_t len)
    {
        if (len > 0xFF)
            return;

        out.reserve(out.size() + len + 7);
        out.push_back(0x55);
        out.push_back(0x55);
        out.push_back(cmd);
        out.push_back(static_cast<uint8_t>(len));
        uint8_t checksum = static_cast<uint8_t>(cmd ^ len);
        for (size_t i = 0; i < len; ++i)
        {
            out.push_back(data[i]);
            checksum ^= data[i];
        }
        out.push_back(checksum);
        out.push_back(0xAA);
        out.push_back(0xAA);
    }

    void NiimbotD110Encoder::connectPacket(std::vector<uint8_t> &out)
    {
        const uint8_t connect[] = {0x55, 0x55, 0xC1, 0x01, 0x01, 0xC1, 0xAA, 0xAA};
        out.push_back(0x03);
        out.insert(out.end(), connect, connect + sizeof(connect));
    }

    void NiimbotD110Encoder::beginJob(std::vector<uint8_t> &out, const PrintSettings &, uint16_t pageRows)
    {
        row_ = 0;
        connectPacket(out);

        const uint8_t density[] = {2};
        packet(out, 0x21, density, sizeof(density));
        const uint8_t labelType[] = {1};
        packet(out, 0x23, labelType, sizeof(labelType));
        const uint8_t one[] = {1};
        packet(out, 0x01, one, sizeof(one));
        packet(out, 0x20, one, sizeof(one));
        packet(out, 0x03, one, sizeof(one));

        const uint8_t pageSize[] = {static_cast<uint8_t>(pageRows >> 8), static_cast<uint8_t>(pageRows),
                                    static_cast<uint8_t>(width_ >> 8), static_cast<uint8_t>(width_)};
        packet(out, 0x13, pageSize, sizeof(pageSize));

        const uint8_t quantity[] = {0, 1};
        packet(out, 0x15, quantity, sizeof(quantity));
    }

    void NiimbotD110Encoder::bitmapRow(std::vector<uint8_t> &out, const uint8_t *row, size_t rowBytes)
    {
        const auto nativeBytes = static_cast<size_t>((width_ + 7) / 8);
        uint8_t payload[255]{};
        if (nativeBytes > sizeof(payload) - 6)
            return;

        size_t blackPixels = 0;
        for (size_t i = 0; i < nativeBytes; ++i)
        {
            payload[i + 6] = i < rowBytes ? row[i] : 0;
            for (uint8_t mask = 0x80; mask; mask >>= 1)
                blackPixels += (payload[i + 6] & mask) != 0;
        }

        payload[0] = static_cast<uint8_t>(row_ >> 8);
        payload[1] = static_cast<uint8_t>(row_);
        payload[2] = static_cast<uint8_t>(blackPixels);
        payload[3] = static_cast<uint8_t>(blackPixels >> 8);
        payload[4] = static_cast<uint8_t>(blackPixels >> 16);
        payload[5] = 1;
        packet(out, 0x85, payload, nativeBytes + 6);
        ++row_;
    }

    void NiimbotD110Encoder::feed(std::vector<uint8_t> &out, uint16_t lines)
    {
        while (lines)
        {
            const auto count = static_cast<uint8_t>(lines > 0xFF ? 0xFF : lines);
            const uint8_t emptyRow[] = {static_cast<uint8_t>(row_ >> 8), static_cast<uint8_t>(row_), count};
            packet(out, 0x84, emptyRow, sizeof(emptyRow));
            row_ = static_cast<uint16_t>(row_ + count);
            lines = static_cast<uint16_t>(lines - count);
        }
    }

    void NiimbotD110Encoder::endJob(std::vector<uint8_t> &out)
    {
        const uint8_t one[] = {1};
        packet(out, 0xE3, one, sizeof(one));
    }

    void NiimbotD110Encoder::finishJob(std::vector<uint8_t> &out)
    {
        const uint8_t one[] = {1};
        packet(out, 0xF3, one, sizeof(one));
    }

    void NiimbotD110Encoder::requestStatus(std::vector<uint8_t> &out)
    {
        const uint8_t one[] = {1};
        packet(out, 0xA3, one, sizeof(one));
    }

    FlowControl NiimbotD110Encoder::parseNotification(const uint8_t *, size_t) const
    {
        return FlowControl::None;
    }

    std::unique_ptr<ProtocolEncoder> createEncoder(ProtocolFamily family, uint16_t widthPx)
    {
        switch (family)
        {
        case ProtocolFamily::CatGfxLegacy:
            return std::unique_ptr<ProtocolEncoder>(new LegacyEncoder(widthPx));
        case ProtocolFamily::CatGfxV2:
            // TODO(catgfx): implement next generation protocol, see docs/CATGFX_TODO.md
            return nullptr;
        case ProtocolFamily::NiimbotD110:
            return std::unique_ptr<ProtocolEncoder>(new NiimbotD110Encoder(widthPx));
        }
        return nullptr;
    }

} // namespace catgfx
