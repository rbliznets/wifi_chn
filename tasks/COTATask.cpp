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
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "esp_pm.h"
#include "CDateTimeSystem.h"
#include <algorithm>
#include <memory>

static const char *TAG = "ota";
ESP_EVENT_DEFINE_BASE(WIFI_CHN_OTA_DRAIN);

static void notifyOtaDrain(void *arg, esp_event_base_t, int32_t, void *)
{
    xTaskNotifyGive(static_cast<TaskHandle_t>(arg));
}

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
    esp_http_client_config_t cfgHTTPS{};
    cfgHTTPS.url = mPath.c_str();
    cfgHTTPS.crt_bundle_attach = esp_crt_bundle_attach;
    cfgHTTPS.buffer_size_tx = 2048;
    // HTTP buffers are allocated with malloc; buffer_caps only affects the OTA upgrade buffer.
    cfgHTTPS.buffer_size = 4096;
    cfgHTTPS.timeout_ms = 10000;
    esp_https_ota_config_t otaConfig{};
    otaConfig.http_config = &cfgHTTPS;
#if CONFIG_SPIRAM
    otaConfig.buffer_caps = MALLOC_CAP_SPIRAM;
#else
    otaConfig.buffer_caps = MALLOC_CAP_DEFAULT;
#endif

    esp_https_ota_handle_t handle = nullptr;
    esp_err_t beginErr = ESP_FAIL;
    // Retry connection failures before any image has been written.
    for (unsigned attempt = 1; attempt <= OTATASK_BEGIN_RETRIES && !mCancel.load(); ++attempt)
    {
        beginErr = esp_https_ota_begin(&otaConfig, &handle);
        if (beginErr == ESP_OK || mCancel.load())
            break;
        ESP_LOGW(TAG, "esp_https_ota_begin failed: %s (attempt %u/%d)", esp_err_to_name(beginErr), attempt, OTATASK_BEGIN_RETRIES);
        if (attempt < OTATASK_BEGIN_RETRIES)
            vTaskDelay(pdMS_TO_TICKS(OTATASK_RETRY_DELAY_MS));
    }

    // Claim the handle before checking cancellation: it may have been requested while begin() blocked.
    // Every later early return aborts; finish() consumes ownership even if it reports an error.
    std::unique_ptr<void, decltype(&esp_https_ota_abort)> ota(beginErr == ESP_OK ? handle : nullptr, esp_https_ota_abort);
    if (mCancel.load())
        return 100;
    if (beginErr != ESP_OK)
        return 102;

    mImageSize.store(esp_https_ota_get_image_size(handle));
    if (mImageDescCallback != nullptr)
    {
        esp_app_desc_t desc;
        if (esp_https_ota_get_img_desc(handle, &desc) != ESP_OK)
            return mCancel.load() ? 100 : 113;
        if (mCancel.load())
            return 100;
        mImageDescCallback(desc);
    }

    // Pause the radio once for the entire image download/flash-write phase instead of
    // tearing down and recreating CRetroProfile on every 4 KB chunk (~720 times).
    struct RadioPauseGuard
    {
        RadioPauseGuard() { WiFiStation::writeEvent(true); }
        ~RadioPauseGuard() { WiFiStation::writeEvent(false); }
        RadioPauseGuard(const RadioPauseGuard &) = delete;
        RadioPauseGuard &operator=(const RadioPauseGuard &) = delete;
    } radioPause;

    while (!mCancel.load())
    {
        const esp_err_t err = mCancel.load() ? ESP_ERR_HTTPS_OTA_IN_PROGRESS : esp_https_ota_perform(handle);
        if (mCancel.load())
            return 100;
        if (err == ESP_OK)
            break;
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS)
            return 103;
        vTaskDelay(1);
    }

    if (mCancel.load())
        return 100;
    if (!esp_https_ota_is_complete_data_received(handle))
        return 103;

    const bool canceled = mCancel.load();
    const esp_err_t finishErr = canceled ? ESP_FAIL : esp_https_ota_finish(ota.release());
    if (canceled)
        return 100;
    return finishErr == ESP_OK ? 0 : 104;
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
