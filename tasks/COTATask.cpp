/*!
    \file
    \brief Класс задачи для HTTPS OTA.
    \authors Близнец Р.А. (r.bliznets@gmail.com)
    \version 0.0.0.1
    \date 24.09.2025
*/

#include "sdkconfig.h"

#if CONFIG_WIFICHN_OTA
#include "COTATask.h"
#include "CTrace.h"
#include "COTASystem.h"
#include "CInflateStream.h"
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_pm.h"
#include "CDateTimeSystem.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>

static const char *TAG = "ota";
ESP_EVENT_DEFINE_BASE(WIFI_CHN_OTA_DRAIN);

namespace
{
constexpr size_t kHttpReadSlice = 4096;
#if CONFIG_SPIRAM
constexpr size_t kWriteChunkSize = 64 * 1024; // Matches 64 KB SPI flash block erase size.
#else
constexpr size_t kWriteChunkSize = 4 * 1024;
#endif
constexpr int kConnectTimeoutMs = 10000;
constexpr int kReadTimeoutMs = 2000;
constexpr unsigned kMaxReadTimeouts = 5; // 10 s total stall budget while polling cancel every 2 s.
constexpr unsigned kMaxRedirects = 10;
constexpr unsigned kMaxAuthRetries = 5;
constexpr size_t kImageHeaderSize =
    sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);

void postOtaEvent(int32_t eventId, const void *data = nullptr, size_t dataSize = 0)
{
    const esp_err_t err = esp_event_post(ESP_HTTPS_OTA_EVENT, eventId, data, dataSize, portMAX_DELAY);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "could not post OTA event %" PRId32 ": %s", eventId, esp_err_to_name(err));
}

bool redirectionRequired(int statusCode)
{
    switch (statusCode)
    {
    case HttpStatus_MovedPermanently:
    case HttpStatus_Found:
    case HttpStatus_SeeOther:
    case HttpStatus_TemporaryRedirect:
    case HttpStatus_PermanentRedirect:
        return true;
    default:
        return false;
    }
}

bool checkHttpsTransport(esp_http_client_handle_t client)
{
#if !CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP
    if (esp_http_client_get_transport_type(client) != HTTP_TRANSPORT_OVER_SSL)
    {
        ESP_LOGE(TAG, "Plain HTTP needs CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP");
        return false;
    }
#else
    (void)client;
#endif
    return true;
}

void drainResponseBody(esp_http_client_handle_t client, char *buf, size_t bufSize)
{
    const int slice = static_cast<int>(std::min(bufSize, kHttpReadSlice));
    while (esp_http_client_read(client, buf, slice) > 0)
    {
    }
}

static void notifyOtaDrain(void *arg, esp_event_base_t, int32_t, void *)
{
    xTaskNotifyGive(static_cast<TaskHandle_t>(arg));
}
} // namespace

COTATask::COTATask(WiFiStation *parent, const char *file, onOtaProgress *progress, onOtaImageDesc *imageDesc)
    : mParent(parent), mPath(file), mProgressCallback(progress), mImageDescCallback(imageDesc)
{
}

bool COTATask::start()
{
    // CBaseTask::vTask unconditionally deletes its queue on exit. Do not launch it
    // if allocation fails, and release the queue if task creation itself fails.
    mTaskQueue = xQueueCreate(OTATASK_LENGTH, sizeof(STaskMessage));
    if (mTaskQueue == nullptr)
        return false;
#if CONFIG_SPIRAM
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(vTask, OTATASK_NAME, OTATASK_STACKSIZE, this, OTATASK_PRIOR,
                                                              &mTaskHandle, OTATASK_CPU, OTATASK_PSRAM ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
#else
    const BaseType_t created = xTaskCreatePinnedToCore(vTask, OTATASK_NAME, OTATASK_STACKSIZE, this, OTATASK_PRIOR,
                                                      &mTaskHandle, OTATASK_CPU);
#endif
    if (created == pdPASS)
        return true;
    vQueueDelete(mTaskQueue);
    mTaskQueue = nullptr;
    return false;
}

void COTATask::event_ota_handler(void *arg, esp_event_base_t, int32_t event_id, void *event_data)
{
    auto *ota = static_cast<COTATask *>(arg);
    if (ota->mProgressCallback == nullptr)
        return;

    switch (event_id)
    {
    case ESP_HTTPS_OTA_START:
        ota->mProgressCallback(0, 1);
        break;
    case ESP_HTTPS_OTA_CONNECTED:
        ota->mProgressCallback(0, 2);
        break;
    case ESP_HTTPS_OTA_WRITE_FLASH:
    {
        const int imageSize = ota->mImageSize.load();
        // A chunked response has no Content-Length; only report terminal progress.
        if (imageSize <= 0 || event_data == nullptr)
            break;
        const int written = *static_cast<const int *>(event_data);
        const int progress = std::clamp(int64_t{written} * 100 / imageSize, int64_t{0}, int64_t{100});
        if (ota->mProgress != progress)
        {
            ota->mProgress = progress;
            ota->mProgressCallback(progress, 3);
        }
        break;
    }
    case ESP_HTTPS_OTA_FINISH:
        ota->mProgressCallback(100, 4);
        break;
    case ESP_HTTPS_OTA_ABORT:
        ota->mProgressCallback(std::max(ota->mProgress, 0), -1);
        break;
    }
}

int16_t COTATask::updateImage()
{
    struct RadioPauseGuard
    {
        RadioPauseGuard() { WiFiStation::writeEvent(true); }
        ~RadioPauseGuard() { WiFiStation::writeEvent(false); }
        RadioPauseGuard(const RadioPauseGuard &) = delete;
        RadioPauseGuard &operator=(const RadioPauseGuard &) = delete;
    };

    postOtaEvent(ESP_HTTPS_OTA_START);
    if (mCancel.load())
        return 100;

    size_t bufSize = kWriteChunkSize;
    auto freeBuf = [](uint8_t *p)
    {
        if (p != nullptr)
            heap_caps_free(p);
    };
#if CONFIG_SPIRAM
    std::unique_ptr<uint8_t, decltype(freeBuf)> writeBuf(
        static_cast<uint8_t *>(heap_caps_malloc(bufSize, MALLOC_CAP_SPIRAM)), freeBuf);
    if (!writeBuf)
    {
        bufSize = kHttpReadSlice;
        writeBuf.reset(static_cast<uint8_t *>(heap_caps_malloc(bufSize, MALLOC_CAP_DEFAULT)));
    }
#else
    std::unique_ptr<uint8_t, decltype(freeBuf)> writeBuf(
        static_cast<uint8_t *>(heap_caps_malloc(bufSize, MALLOC_CAP_DEFAULT)), freeBuf);
#endif
    if (!writeBuf || bufSize < kImageHeaderSize)
        return 102;

    esp_http_client_config_t cfgHTTPS{};
    cfgHTTPS.url = mPath.c_str();
    cfgHTTPS.crt_bundle_attach = esp_crt_bundle_attach;
#if !CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP
    cfgHTTPS.transport_type = HTTP_TRANSPORT_OVER_SSL;
#endif
    cfgHTTPS.buffer_size_tx = 2048;
    cfgHTTPS.buffer_size = kHttpReadSlice;
    cfgHTTPS.timeout_ms = kConnectTimeoutMs;

    auto closeHttp = [](esp_http_client_handle_t c)
    {
        if (c != nullptr)
        {
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }
    };
    std::unique_ptr<esp_http_client, decltype(closeHttp)> http(nullptr, closeHttp);
    esp_err_t connectErr = ESP_FAIL;

    // Retry connection failures before any image has been written.
    for (unsigned attempt = 1; attempt <= OTATASK_BEGIN_RETRIES && !mCancel.load(); ++attempt)
    {
        http.reset(esp_http_client_init(&cfgHTTPS));
        if (!http)
        {
            connectErr = ESP_FAIL;
        }
        else if (!checkHttpsTransport(http.get()))
        {
            connectErr = ESP_ERR_INVALID_ARG;
            http.reset();
        }
        else
        {
            unsigned redirectsLeft = kMaxRedirects;
            unsigned authRetries = kMaxAuthRetries;
            connectErr = ESP_FAIL;
            while (!mCancel.load())
            {
                connectErr = esp_http_client_open(http.get(), 0);
                if (connectErr != ESP_OK)
                    break;
                if (esp_http_client_fetch_headers(http.get()) < 0)
                {
                    connectErr = ESP_FAIL;
                    break;
                }
                const int status = esp_http_client_get_status_code(http.get());
                if (status == HttpStatus_Ok)
                {
                    connectErr = ESP_OK;
                    break;
                }
                if (redirectionRequired(status))
                {
                    if (redirectsLeft == 0)
                    {
                        ESP_LOGE(TAG, "Too many HTTP redirects");
                        connectErr = ESP_ERR_HTTP_MAX_REDIRECT;
                        break;
                    }
                    --redirectsLeft;
                    connectErr = esp_http_client_set_redirection(http.get());
                    if (connectErr != ESP_OK || !checkHttpsTransport(http.get()))
                    {
                        connectErr = ESP_FAIL;
                        break;
                    }
                    drainResponseBody(http.get(), reinterpret_cast<char *>(writeBuf.get()), bufSize);
                    continue;
                }
                if (status == HttpStatus_Unauthorized && authRetries > 0)
                {
                    --authRetries;
                    connectErr = esp_http_client_add_auth(http.get());
                    if (connectErr != ESP_OK)
                        break;
                    drainResponseBody(http.get(), reinterpret_cast<char *>(writeBuf.get()), bufSize);
                    continue;
                }
                ESP_LOGE(TAG, "Unexpected HTTP status: %d", status);
                connectErr = ESP_FAIL;
                break;
            }
            if (connectErr != ESP_OK)
                http.reset();
        }
        if (connectErr == ESP_OK || mCancel.load())
            break;
        ESP_LOGW(TAG, "HTTP OTA connect failed: %s (attempt %u/%d)", esp_err_to_name(connectErr), attempt, OTATASK_BEGIN_RETRIES);
        if (attempt < OTATASK_BEGIN_RETRIES)
            vTaskDelay(pdMS_TO_TICKS(OTATASK_RETRY_DELAY_MS));
    }

    if (mCancel.load())
        return 100;
    if (connectErr != ESP_OK || !http)
        return 102;

    const esp_partition_t *partition = esp_ota_get_next_update_partition(nullptr);
    if (partition == nullptr || partition->type != ESP_PARTITION_TYPE_APP)
    {
        ESP_LOGE(TAG, "No suitable passive OTA app partition found");
        return 102;
    }

    postOtaEvent(ESP_HTTPS_OTA_CONNECTED);
    esp_http_client_set_timeout_ms(http.get(), kReadTimeoutMs);

    esp_ota_handle_t otaHandle = 0;
    bool otaActive = false;
    struct OtaAbortGuard
    {
        esp_ota_handle_t &handle;
        bool &active;
        ~OtaAbortGuard()
        {
            if (active)
                esp_ota_abort(handle);
        }
    } otaAbort{otaHandle, otaActive};

    auto abortWith = [this](int16_t code) -> int16_t
    {
        if (mCancel.load())
            return 100;
        postOtaEvent(ESP_HTTPS_OTA_ABORT);
        return code;
    };

    const int64_t contentLen = esp_http_client_get_content_length(http.get());
    mImageSize.store((contentLen > 0 && contentLen <= INT_MAX) ? static_cast<int>(contentLen) : -1);

    // Peek the first 2 bytes to detect raw ESP32 image (0xE9) vs gzip (0x1F 0x8B) or zlib (0x78 xx).
    uint8_t head[2] = {};
    size_t headLen = 0;
    unsigned timeouts = 0;
    while (headLen < sizeof(head) && !mCancel.load())
    {
        const int r = esp_http_client_read(http.get(),
                                           reinterpret_cast<char *>(head + headLen),
                                           static_cast<int>(sizeof(head) - headLen));
        if (r > 0)
        {
            headLen += static_cast<size_t>(r);
            timeouts = 0;
            continue;
        }
        if (r == -ESP_ERR_HTTP_EAGAIN)
        {
            if (++timeouts >= kMaxReadTimeouts)
                return abortWith(113);
            continue;
        }
        return abortWith(113);
    }
    if (mCancel.load())
        return 100;

    const bool compressed = CInflateStream::isCompressedHeader(head[0], head[1]);
    if (!compressed && contentLen > 0 && static_cast<uint64_t>(contentLen) > partition->size)
    {
        ESP_LOGE(TAG, "Image size %" PRId64 " exceeds partition size %" PRIu32, contentLen, partition->size);
        return abortWith(103);
    }

    auto verifyImageHeader = [this](const uint8_t *hdrBuf, int16_t &errCode) -> bool
    {
        const auto *imgHdr = reinterpret_cast<const esp_image_header_t *>(hdrBuf);
        const auto *appDesc = reinterpret_cast<const esp_app_desc_t *>(
            hdrBuf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
        if (appDesc->magic_word != ESP_APP_DESC_MAGIC_WORD)
        {
            ESP_LOGE(TAG, "Incorrect app descriptor magic");
            errCode = 113;
            return false;
        }
#if CONFIG_ESP_HTTPS_OTA_VERIFY_SPI_MODE
        const esp_app_desc_t *verifyDesc = appDesc;
#else
        const esp_app_desc_t *verifyDesc = nullptr;
#endif
        if (esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP, imgHdr, verifyDesc) != ESP_OK)
        {
            errCode = 103;
            return false;
        }
        if (mImageDescCallback != nullptr)
        {
            esp_app_desc_t desc = *appDesc;
            mImageDescCallback(desc);
        }
        return true;
    };

    size_t chunkLen = 0;
    uint64_t totalWritten = 0;
    int totalDownloaded = static_cast<int>(headLen);

    auto flushWriteBuf = [&]() -> bool
    {
        if (chunkLen == 0)
            return true;
        if (totalWritten + chunkLen > partition->size)
        {
            ESP_LOGE(TAG, "Unpacked image exceeds partition size %" PRIu32, partition->size);
            return false;
        }
        esp_err_t writeErr = ESP_OK;
        {
            RadioPauseGuard radioPause;
            if (!otaActive)
            {
                // An unfinished local ("ota" JSON) transfer keeps the SDK handle for the
                // passive slot, so esp_ota_begin would answer ESP_ERR_OTA_ALREADY_IN_PROGRESS
                // until reboot. A newly started HTTPS OTA replaces that session.
                COTASystem::abort();
                writeErr = esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &otaHandle);
                if (writeErr == ESP_OK)
                    otaActive = true;
            }
            if (writeErr == ESP_OK)
                writeErr = esp_ota_write(otaHandle, writeBuf.get(), chunkLen);
        }
        if (writeErr != ESP_OK)
        {
            ESP_LOGE(TAG, "OTA flash write failed: %s", esp_err_to_name(writeErr));
            return false;
        }
        totalWritten += chunkLen;
        chunkLen = 0;
        // Progress against HTTP Content-Length must use downloaded bytes when compressed.
        const int progressBytes = compressed
                                      ? totalDownloaded
                                      : static_cast<int>(std::min<uint64_t>(totalWritten, INT_MAX));
        postOtaEvent(ESP_HTTPS_OTA_WRITE_FLASH, &progressBytes, sizeof(progressBytes));
        vTaskDelay(1);
        return true;
    };

    if (!compressed)
    {
        std::memcpy(writeBuf.get(), head, headLen);
        chunkLen = headLen;
        // Read and verify the image header while the radio stays active.
        timeouts = 0;
        while (chunkLen < kImageHeaderSize && !mCancel.load())
        {
            const int r = esp_http_client_read(http.get(),
                                               reinterpret_cast<char *>(writeBuf.get() + chunkLen),
                                               static_cast<int>(kImageHeaderSize - chunkLen));
            if (r > 0)
            {
                chunkLen += static_cast<size_t>(r);
                timeouts = 0;
                continue;
            }
            if (r == -ESP_ERR_HTTP_EAGAIN)
            {
                if (++timeouts >= kMaxReadTimeouts)
                    return abortWith(113);
                continue;
            }
            return abortWith(113);
        }
        if (mCancel.load())
            return 100;

        int16_t hdrErr = 103;
        if (!verifyImageHeader(writeBuf.get(), hdrErr))
            return abortWith(hdrErr);

        // Download each chunk over HTTPS with the radio active, and pause the radio only
        // for the flash write so OTA progress events and over-the-air commands keep working.
        bool eof = false;
        while (!mCancel.load())
        {
            timeouts = 0;
            while (chunkLen < bufSize && !mCancel.load())
            {
                const size_t toRead = std::min(kHttpReadSlice, bufSize - chunkLen);
                const int r = esp_http_client_read(http.get(),
                                                   reinterpret_cast<char *>(writeBuf.get() + chunkLen),
                                                   static_cast<int>(toRead));
                if (r > 0)
                {
                    chunkLen += static_cast<size_t>(r);
                    timeouts = 0;
                    continue;
                }
                if (r == -ESP_ERR_HTTP_EAGAIN)
                {
                    if (++timeouts >= kMaxReadTimeouts)
                        return abortWith(103);
                    continue;
                }
                if (r == 0)
                {
                    if (esp_http_client_is_complete_data_received(http.get()))
                    {
                        eof = true;
                        break;
                    }
                    ESP_LOGE(TAG, "Connection closed before complete data was received");
                    return abortWith(103);
                }
                ESP_LOGE(TAG, "HTTP read failed: %d", r);
                return abortWith(103);
            }

            if (mCancel.load())
                return 100;

            if (!flushWriteBuf())
                return abortWith(103);

            if (eof)
                break;
        }
    }
    else
    {
        // Transparent gzip/zlib decompression into writeBuf (64 KB flash chunks in PSRAM).
        std::unique_ptr<uint8_t, decltype(freeBuf)> httpBuf(
#if CONFIG_SPIRAM
            static_cast<uint8_t *>(heap_caps_malloc(kHttpReadSlice, MALLOC_CAP_SPIRAM)),
#else
            static_cast<uint8_t *>(heap_caps_malloc(kHttpReadSlice, MALLOC_CAP_DEFAULT)),
#endif
            freeBuf);
        if (!httpBuf)
            httpBuf.reset(static_cast<uint8_t *>(heap_caps_malloc(kHttpReadSlice, MALLOC_CAP_DEFAULT)));
        CInflateStream inflate;
        if (!httpBuf || !inflate.begin(CInflateStream::EFormat::Auto))
            return abortWith(102);

        bool headerChecked = false;
        int16_t streamErr = 103;
        auto onUnpacked = [&](const uint8_t *data, size_t size) -> bool
        {
            while (size > 0)
            {
                if (mCancel.load())
                {
                    streamErr = 100;
                    return false;
                }
                const size_t space = bufSize - chunkLen;
                const size_t take = std::min(space, size);
                std::memcpy(writeBuf.get() + chunkLen, data, take);
                chunkLen += take;
                data += take;
                size -= take;

                if (!headerChecked && chunkLen >= kImageHeaderSize)
                {
                    if (!verifyImageHeader(writeBuf.get(), streamErr))
                        return false;
                    headerChecked = true;
                }
                if (chunkLen == bufSize)
                {
                    if (!headerChecked)
                    {
                        streamErr = 113;
                        return false;
                    }
                    if (!flushWriteBuf())
                    {
                        streamErr = 103;
                        return false;
                    }
                }
            }
            return true;
        };

        if (!inflate.feed(head, headLen, onUnpacked))
            return (streamErr == 100) ? 100 : abortWith(streamErr);

        bool eof = false;
        timeouts = 0;
        while (!mCancel.load() && !eof)
        {
            const int r = esp_http_client_read(http.get(),
                                               reinterpret_cast<char *>(httpBuf.get()),
                                               static_cast<int>(kHttpReadSlice));
            if (r > 0)
            {
                timeouts = 0;
                totalDownloaded += r;
                if (!inflate.feed(httpBuf.get(), static_cast<size_t>(r), onUnpacked))
                    return (streamErr == 100) ? 100 : abortWith(streamErr);
                continue;
            }
            if (r == -ESP_ERR_HTTP_EAGAIN)
            {
                if (++timeouts >= kMaxReadTimeouts)
                    return abortWith(103);
                continue;
            }
            if (r == 0)
            {
                if (esp_http_client_is_complete_data_received(http.get()))
                {
                    eof = true;
                    break;
                }
                ESP_LOGE(TAG, "Connection closed before complete data was received");
                return abortWith(103);
            }
            ESP_LOGE(TAG, "HTTP read failed: %d", r);
            return abortWith(103);
        }

        if (mCancel.load())
            return 100;

        if (!inflate.finish(onUnpacked))
            return (streamErr == 100) ? 100 : abortWith(streamErr);
        if (!headerChecked)
            return abortWith(113);
        if (!flushWriteBuf())
            return abortWith(103);
        inflate.reset();
    }

    if (mCancel.load())
        return 100;
    if (!otaActive || !esp_http_client_is_complete_data_received(http.get()))
        return abortWith(103);

    // Give CLogicTask (which may run on the other core) a moment to queue the 100% progress
    // packet before pausing the radio for image verification and boot partition update.
    vTaskDelay(pdMS_TO_TICKS(10));

    const bool canceled = mCancel.load();
    if (canceled)
        return 100;

    esp_err_t finishErr = ESP_OK;
    {
        RadioPauseGuard radioPause;
        otaActive = false; // esp_ota_end consumes the handle even on error.
        finishErr = esp_ota_end(otaHandle);
        if (finishErr == ESP_OK)
            finishErr = esp_ota_set_boot_partition(partition);
    }
    if (finishErr != ESP_OK)
    {
        ESP_LOGE(TAG, "OTA finalize failed: %s", esp_err_to_name(finishErr));
        return abortWith(104);
    }
    postOtaEvent(ESP_HTTPS_OTA_FINISH);
    return 0;
}

void COTATask::run()
{
#ifndef CONFIG_FREERTOS_CHECK_STACKOVERFLOW_NONE
    const UBaseType_t initialStack = uxTaskGetStackHighWaterMark2(nullptr);
#endif
#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t pmLock = nullptr;
    const bool pmLocked = esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "ota", &pmLock) == ESP_OK &&
                          esp_pm_lock_acquire(pmLock) == ESP_OK;
#endif

    // Disable modem sleep during the download; restore the original setting before exit.
    wifi_ps_type_t prevPsType;
    const bool restorePs = esp_wifi_get_ps(&prevPsType) == ESP_OK && esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;

#if CONFIG_WIFICHN_SYNC_TIME
    if (!CDateTimeSystem::isSync() && mParent->mStartSyncTime.load())
    {
        // TLS certificate validation needs a synchronized clock.
        unsigned cnt = 0;
        constexpr unsigned maxTicks = OTATASK_NTP_TIMEOUT_MS / 200;
        while (mParent->mStartSyncTime.load() && !mCancel.load())
        {
            if (cnt >= maxTicks)
            {
                ESP_LOGW(TAG, "NTP sync timed out after %u ms, continuing with current clock", (unsigned)OTATASK_NTP_TIMEOUT_MS);
                break;
            }
            if (cnt++ % 5 == 0 && mProgressCallback != nullptr)
                mProgressCallback(0, 10);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
#endif

    int16_t result = 100;
    if (!mCancel.load())
    {
        result = 101;
        esp_event_handler_instance_t drain = nullptr;
        esp_event_handler_instance_t events = nullptr;
        if (esp_event_handler_instance_register(WIFI_CHN_OTA_DRAIN, 0, notifyOtaDrain, xTaskGetCurrentTaskHandle(), &drain) == ESP_OK)
        {
            if (esp_event_handler_instance_register(ESP_HTTPS_OTA_EVENT, ESP_EVENT_ANY_ID, event_ota_handler, this, &events) == ESP_OK)
            {
                result = updateImage();
                // SDK OTA events are queued. Drain through a FIFO marker after the last SDK call so
                // terminal notifications are delivered and remaining events cannot reach the next OTA.
                const auto err = esp_event_post(WIFI_CHN_OTA_DRAIN, 0, nullptr, 0, portMAX_DELAY);
                if (err == ESP_OK)
                    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                else
                    ESP_LOGW(TAG, "could not drain OTA events: %s", esp_err_to_name(err));

                // ESP-IDF 6.1.1 takes the dispatch mutex on instance unregister from another task:
                // on return no active or future callback can still use this registration.
                ESP_ERROR_CHECK(esp_event_handler_instance_unregister(ESP_HTTPS_OTA_EVENT, ESP_EVENT_ANY_ID, events));
            }
            ESP_ERROR_CHECK(esp_event_handler_instance_unregister(WIFI_CHN_OTA_DRAIN, 0, drain));
        }
    }

    if (restorePs)
        esp_wifi_set_ps(prevPsType);
#if CONFIG_PM_ENABLE
    if (pmLocked)
        esp_pm_lock_release(pmLock);
    if (pmLock != nullptr)
        esp_pm_lock_delete(pmLock);
#endif

    if (mProgressCallback != nullptr)
        mProgressCallback(100, result);

#ifndef CONFIG_FREERTOS_CHECK_STACKOVERFLOW_NONE
    const UBaseType_t freeStack = uxTaskGetStackHighWaterMark2(nullptr);
    if (freeStack != initialStack)
        TDEC("free ota stack", freeStack);
#endif
}
#endif
