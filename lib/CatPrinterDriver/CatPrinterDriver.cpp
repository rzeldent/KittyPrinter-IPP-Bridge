/**
 * @file CatPrinterDriver.cpp
 * @brief Implementation of the on-demand Cat Printer BLE transport.
 */
#include "CatPrinterDriver.h"

#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <vector>

#include "Logging.h"
#include "SystemStats.h"
#include "TextRenderer.h"
#include "Watchdog.h"

static const char *TAG = "driver";

/** Bytes collected before a flush when streaming bitmap rows. */
static constexpr size_t kStreamBufferBytes = 1024;

CatPrinterDriver::CatPrinterDriver() = default;

CatPrinterDriver::~CatPrinterDriver()
{
    disconnect();
}

const char *CatPrinterDriver::errorString(Error error)
{
    switch (error)
    {
    case Error::None:
        return "none";
    case Error::ConnectFailed:
        return "connect failed";
    case Error::ServiceNotFound:
        return "print service not found";
    case Error::CharacteristicNotFound:
        return "print characteristic not found";
    case Error::UnsupportedProtocol:
        return "unsupported protocol";
    case Error::NotConnected:
        return "not connected";
    case Error::Disconnected:
        return "disconnected while printing";
    case Error::WriteFailed:
        return "write failed";
    case Error::FlowTimeout:
        return "printer busy (flow control timeout)";
    case Error::Cancelled:
        return "cancelled";
    case Error::InvalidBitmap:
        return "bitmap is too large for this printer";
    case Error::ResponseTimeout:
        return "printer response timeout";
    case Error::PrintTimeout:
        return "printer did not finish the page in time";
    }
    return "unknown";
}

bool CatPrinterDriver::fail(Error error)
{
    error_ = error;
    return false;
}

// ---------------------------------------------------------------------------
// Connection management
// ---------------------------------------------------------------------------
bool CatPrinterDriver::connect(const std::string &mac, uint8_t addrType, const PrinterProfile &profile)
{
    disconnect();
    error_ = Error::None;
    profile_ = &profile;
    mac_ = mac;
    paused_ = false;
    flowPauses_ = 0;
    niimbotResponseCommand_ = 0;
    niimbotResponseSerial_ = 0;
    niimbotPageIndex_ = 0;

    encoder_ = catgfx::createEncoder(profile.protocol, profile.printWidthPx);
    if (!encoder_)
    {
        LOG_E(TAG, "Profile %s uses unsupported protocol %s", profile.profileName.c_str(),
              catgfx::familyName(profile.protocol));
        return fail(Error::UnsupportedProtocol);
    }

    const auto progressLevel = options_.verbose ? LogLevel::Info : LogLevel::Debug;
    bool connected = false;
    for (uint8_t attempt = 1; attempt <= options_.connectAttempts && !connected; ++attempt)
    {
        watchdog::feed();
        Logger::instance().log(progressLevel, TAG, "Connecting to %s (attempt %u/%u)", mac.c_str(), attempt,
                               options_.connectAttempts);
        connected = attemptConnect(mac, addrType);
        if (!connected)
        {
            SystemStats::instance().bleConnectFailures++;
            disconnect();
            if (attempt < options_.connectAttempts)
                vTaskDelay(pdMS_TO_TICKS(options_.retryDelayMs * attempt)); // linear back-off
        }
    }
    if (!connected)
    {
        Logger::instance().log(options_.verbose ? LogLevel::Warn : LogLevel::Debug, TAG, "Unable to connect to %s",
                               mac.c_str());
        return fail(Error::ConnectFailed);
    }

    if (!discoverServices() || !discoverCharacteristics())
    {
        disconnect();
        return false;
    }

    Logger::instance().log(progressLevel, TAG, "Connected to %s (MTU %u, %s)", mac.c_str(), mtu(),
                           writeWithResponse_ ? "write with response" : "write without response");
    return true;
}

bool CatPrinterDriver::attemptConnect(const std::string &mac, uint8_t addrType)
{
    client_ = NimBLEDevice::createClient();
    if (!client_)
    {
        LOG_E(TAG, "No free BLE client slot");
        return false;
    }
    client_->setConnectTimeout(options_.connectTimeoutMs);
    // 15-30 ms connection interval: fast enough for bitmap streaming, tolerant for cheap printers.
    client_->setConnectionParams(12, 24, 0, 400);

    const NimBLEAddress address(mac, addrType);
    return client_->connect(address, true, false, true);
}

bool CatPrinterDriver::discoverServices()
{
    // Full discovery is cheap on these devices (2-4 services) and lets us fall back
    // to a characteristic search when a variant moves the print characteristic.
    const auto &services = client_->getServices(true);
    if (services.empty())
    {
        LOG_W(TAG, "%s exposes no GATT services", mac_.c_str());
        return fail(Error::ServiceNotFound);
    }
    LOG_D(TAG, "%s exposes %u services", mac_.c_str(), static_cast<unsigned>(services.size()));
    return true;
}

bool CatPrinterDriver::discoverCharacteristics()
{
    writeChar_ = nullptr;
    notifyChar_ = nullptr;

    NimBLERemoteService *service = client_->getService(profile_->serviceUUID);
    if (service)
    {
        writeChar_ = service->getCharacteristic(profile_->writeUUID);
        if (profile_->notifyUUID.bitSize() != 0)
            notifyChar_ = service->getCharacteristic(profile_->notifyUUID);
    }

    if (!writeChar_)
    {
        // Fallback: look for the write characteristic in any service.
        for (NimBLERemoteService *svc : client_->getServices(false))
        {
            NimBLERemoteCharacteristic *c = svc->getCharacteristic(profile_->writeUUID);
            if (c)
            {
                writeChar_ = c;
                if (!notifyChar_ && profile_->notifyUUID.bitSize() != 0)
                    notifyChar_ = svc->getCharacteristic(profile_->notifyUUID);
                break;
            }
        }
    }

    if (!writeChar_)
    {
        LOG_W(TAG, "%s: write characteristic %s not found", mac_.c_str(), profile_->writeUUID.toString().c_str());
        return fail(service ? Error::CharacteristicNotFound : Error::ServiceNotFound);
    }

    writeWithResponse_ = !writeChar_->canWriteNoResponse() && writeChar_->canWrite();

    if (notifyChar_ && (notifyChar_->canNotify() || notifyChar_->canIndicate()))
    {
        const auto ok = notifyChar_->subscribe(
            notifyChar_->canNotify(),
            [this](NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
                handleNotification(data, len);
            },
            true);
        if (!ok)
            LOG_W(TAG, "%s: notification subscription failed", mac_.c_str());
    }
    return true;
}

void CatPrinterDriver::handleNotification(const uint8_t *data, size_t len)
{
    if (!encoder_)
        return;

    if (profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110)
    {
        for (size_t offset = 0; len - offset >= 7;)
        {
            if (data[offset] != 0x55 || data[offset + 1] != 0x55)
            {
                ++offset;
                continue;
            }
            const auto payloadBytes = static_cast<size_t>(data[offset + 3]);
            const auto frameBytes = payloadBytes + 7;
            if (frameBytes > len - offset)
                break;

            uint8_t checksum = 0;
            for (size_t i = offset + 2; i < offset + 4 + payloadBytes; ++i)
                checksum ^= data[i];
            if (data[offset + frameBytes - 2] != 0xAA || data[offset + frameBytes - 1] != 0xAA ||
                data[offset + 4 + payloadBytes] != checksum)
            {
                ++offset;
                continue;
            }

            niimbotResponseCommand_ = data[offset + 2];
            if (data[offset + 2] == 0xB3 && payloadBytes >= 2)
                niimbotPageIndex_ = static_cast<uint16_t>((data[offset + 4] << 8) | data[offset + 5]);
            niimbotResponseSerial_++;
            offset += frameBytes;
        }
        return;
    }

    switch (encoder_->parseNotification(data, len))
    {
    case catgfx::FlowControl::Pause:
        paused_ = true;
        flowPauses_++;
        LOG_D(TAG, "%s: printer paused transfer", mac_.c_str());
        break;
    case catgfx::FlowControl::Resume:
        paused_ = false;
        LOG_D(TAG, "%s: printer resumed transfer", mac_.c_str());
        break;
    case catgfx::FlowControl::None:
        break;
    }
}

void CatPrinterDriver::disconnect()
{
    if (client_)
    {
        if (client_->isConnected())
        {
            client_->disconnect();
            // Give the controller a moment to tear down the link before the client is deleted.
            for (int i = 0; i < 20 && client_->isConnected(); ++i)
                vTaskDelay(pdMS_TO_TICKS(25));
            LOG_D(TAG, "Disconnected from %s", mac_.c_str());
        }
        NimBLEDevice::deleteClient(client_);
        client_ = nullptr;
    }
    writeChar_ = nullptr;
    notifyChar_ = nullptr;
    paused_ = false;
}

bool CatPrinterDriver::isConnected() const
{
    return client_ && client_->isConnected();
}

uint16_t CatPrinterDriver::mtu() const
{
    return isConnected() ? client_->getMTU() : 0;
}

// ---------------------------------------------------------------------------
// Data transfer
// ---------------------------------------------------------------------------
bool CatPrinterDriver::waitWhilePaused()
{
    if (!paused_)
        return true;
    const auto start = xTaskGetTickCount();
    while (paused_)
    {
        if (!isConnected())
            return fail(Error::Disconnected);
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(options_.flowPauseTimeoutMs))
        {
            LOG_W(TAG, "%s: printer did not resume within %u ms", mac_.c_str(),
                  static_cast<unsigned>(options_.flowPauseTimeoutMs));
            paused_ = false;
            return fail(Error::FlowTimeout);
        }
        watchdog::feed();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

bool CatPrinterDriver::writeChunk(const uint8_t *data, size_t len)
{
    // The NimBLE host can temporarily run out of mbufs when writing without
    // response; back off briefly and retry before declaring failure.
    for (int attempt = 0; attempt < 5; ++attempt)
    {
        if (!isConnected())
            return fail(Error::Disconnected);
        if (writeChar_->writeValue(data, len, writeWithResponse_))
            return true;
        vTaskDelay(pdMS_TO_TICKS(20 * (attempt + 1)));
    }
    return fail(Error::WriteFailed);
}

bool CatPrinterDriver::sendRaw(const uint8_t *data, size_t len)
{
    if (!isConnected() || !writeChar_)
        return fail(Error::NotConnected);

    if (profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110)
        return sendNiimbotPackets(data, len);

    const auto currentMtu = mtu();
    size_t chunk = options_.chunkSize ? options_.chunkSize : 20;
    if (currentMtu > 3 && chunk > static_cast<size_t>(currentMtu - 3))
        chunk = currentMtu - 3;
    if (chunk < 20)
        chunk = 20;

    // Older saved settings used 4 ms, which can overrun the printer's receive buffer.
    const auto packetDelayMs = std::max<uint32_t>(20, options_.packetDelayMs);
    size_t offset = 0;
    while (offset < len)
    {
        if (!waitWhilePaused())
            return false;
        const auto n = (len - offset) < chunk ? (len - offset) : chunk;
        if (!writeChunk(data + offset, n))
        {
            LOG_W(TAG, "%s: %s after %u/%u bytes", mac_.c_str(), errorString(error_), static_cast<unsigned>(offset),
                  static_cast<unsigned>(len));
            return false;
        }
        offset += n;
        vTaskDelay(pdMS_TO_TICKS(packetDelayMs));
    }
    return true;
}

bool CatPrinterDriver::sendNiimbotPackets(const uint8_t *data, size_t len)
{
    size_t offset = 0;
    const auto packetDelayMs = std::max<uint32_t>(20, options_.packetDelayMs);
    while (offset < len)
    {
        const auto packetStart = offset;
        if (data[offset] == 0x03)
            ++offset;
        if (len - offset < 7 || data[offset] != 0x55 || data[offset + 1] != 0x55)
            return fail(Error::WriteFailed);

        const auto packetBytes = static_cast<size_t>(data[offset + 3]) + 7;
        if (packetBytes > len - offset || data[offset + packetBytes - 2] != 0xAA ||
            data[offset + packetBytes - 1] != 0xAA)
            return fail(Error::WriteFailed);

        uint8_t expectedResponse = 0;
        switch (data[offset + 2])
        {
        case 0x01:
            expectedResponse = 0x02;
            break;
        case 0x03:
            expectedResponse = 0x04;
            break;
        case 0x13:
            expectedResponse = 0x14;
            break;
        case 0x15:
            expectedResponse = 0x16;
            break;
        case 0x20:
            expectedResponse = 0x30;
            break;
        case 0x21:
            expectedResponse = 0x31;
            break;
        case 0x23:
            expectedResponse = 0x33;
            break;
        case 0xA3:
            expectedResponse = 0xB3;
            break;
        case 0xC1:
            expectedResponse = 0xC2;
            break;
        case 0xE3:
            expectedResponse = 0xE4;
            break;
        case 0xF3:
            expectedResponse = 0xF4;
            break;
        default:
            break;
        }

        const auto serial = niimbotResponseSerial_.load();
        const auto prefixBytes = offset - packetStart;
        if (!writeChunk(data + packetStart, packetBytes + prefixBytes))
            return false;
        if (expectedResponse && !waitForNiimbotResponse(expectedResponse, serial))
            return false;

        offset += packetBytes;
        vTaskDelay(pdMS_TO_TICKS(packetDelayMs));
    }
    return true;
}

bool CatPrinterDriver::waitForNiimbotResponse(uint8_t response, uint32_t serial)
{
    const auto start = xTaskGetTickCount();
    while (niimbotResponseSerial_.load() == serial || niimbotResponseCommand_.load() != response)
    {
        if (!isConnected())
            return fail(Error::Disconnected);
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(options_.responseTimeoutMs))
            return fail(Error::ResponseTimeout);
        watchdog::feed();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

bool CatPrinterDriver::waitForNiimbotPage()
{
    const auto start = xTaskGetTickCount();
    while (niimbotPageIndex_.load() < 1)
    {
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(options_.printTimeoutMs))
            return fail(Error::PrintTimeout);

        std::vector<uint8_t> status;
        encoder_->requestStatus(status);
        if (!sendRaw(status.data(), status.size()))
            return false;
        watchdog::feed();
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    return true;
}

bool CatPrinterDriver::flush(std::vector<uint8_t> &buffer)
{
    if (buffer.empty())
        return true;
    const auto ok = sendRaw(buffer.data(), buffer.size());
    buffer.clear();
    return ok;
}

bool CatPrinterDriver::printBitmap(const raster::MonoBitmap &bitmap, const catgfx::PrintSettings &settings,
                                   uint16_t feedLines, const ProgressFn &progress)
{
    if (!isConnected() || !encoder_)
        return fail(Error::NotConnected);

    const auto niimbot = profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110;
    if (niimbot && (bitmap.height == 0 || bitmap.height + feedLines > 0xFFFF))
        return fail(Error::InvalidBitmap);

    std::vector<uint8_t> buffer;
    buffer.reserve(kStreamBufferBytes + 128);

    if (niimbot)
        niimbotPageIndex_ = 0;
    encoder_->beginJob(buffer, settings, static_cast<uint16_t>(bitmap.height + feedLines));
    if (niimbot && !flush(buffer))
        return false;
    const auto rowBytes = bitmap.rowBytes();
    for (uint32_t y = 0; y < bitmap.height; ++y)
    {
        encoder_->bitmapRow(buffer, bitmap.row(y), rowBytes);
        if (niimbot && !flush(buffer))
            return false;
        if (buffer.size() >= kStreamBufferBytes && !flush(buffer))
            return false;
        if (progress && (y % 16 == 0 || y + 1 == bitmap.height) && !progress(y + 1, bitmap.height))
        {
            // Finish the job cleanly so the printer does not wait for more rows.
            buffer.clear();
            encoder_->endJob(buffer);
            flush(buffer);
            if (niimbot)
            {
                auto *niimbotEncoder = static_cast<catgfx::NiimbotD110Encoder *>(encoder_.get());
                niimbotEncoder->finishJob(buffer);
                flush(buffer);
            }
            return fail(Error::Cancelled);
        }
        if ((y & 63) == 0)
            watchdog::feed();
    }
    if (feedLines)
        encoder_->feed(buffer, feedLines);
    encoder_->endJob(buffer);
    if (!flush(buffer))
        return false;
    if (niimbot)
    {
        if (!waitForNiimbotPage())
            return false;
        auto *niimbotEncoder = static_cast<catgfx::NiimbotD110Encoder *>(encoder_.get());
        niimbotEncoder->finishJob(buffer);
        if (!flush(buffer))
            return false;
    }

    // Allow the printer to drain its buffer before the caller disconnects;
    // some models drop queued rows when the link closes too early.
    const auto drainMs = 300 + bitmap.height / 4;
    vTaskDelay(pdMS_TO_TICKS(drainMs > 3000 ? 3000 : drainMs));
    return true;
}

bool CatPrinterDriver::feedPaper(uint16_t lines)
{
    if (!isConnected() || !encoder_)
        return fail(Error::NotConnected);
    std::vector<uint8_t> buffer;
    if (profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110)
    {
        if (!lines)
            return true;
        niimbotPageIndex_ = 0;
        encoder_->beginJob(buffer, catgfx::PrintSettings{}, lines);
    }
    encoder_->feed(buffer, lines);
    if (profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110)
    {
        encoder_->endJob(buffer);
        if (!flush(buffer) || !waitForNiimbotPage())
            return false;
        auto *niimbotEncoder = static_cast<catgfx::NiimbotD110Encoder *>(encoder_.get());
        niimbotEncoder->finishJob(buffer);
    }
    return flush(buffer);
}

bool CatPrinterDriver::ping()
{
    if (!isConnected() || !encoder_)
        return fail(Error::NotConnected);
    std::vector<uint8_t> buffer;
    if (profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110)
        catgfx::NiimbotD110Encoder::connectPacket(buffer);
    encoder_->requestStatus(buffer);
    if (!flush(buffer))
        return false;
    vTaskDelay(pdMS_TO_TICKS(200)); // let the printer process the request before the link closes
    return true;
}

bool CatPrinterDriver::identify(const std::string &displayName, const std::string &mac,
                                const catgfx::PrintSettings &settings)
{
    const uint16_t width = profile_ ? profile_->printWidthPx : 384;
    auto page = raster::buildIdentifyPage(displayName, mac, width);
    // D110 advances label stock as part of the page, rather than as a separate feed command.
    const auto niimbot = profile_ && profile_->protocol == catgfx::ProtocolFamily::NiimbotD110;
    if (!printBitmap(page, settings, niimbot ? 20 * kRowsPerMm : 0))
        return false;
    return niimbot || feedPaper(20 * kRowsPerMm);
}
