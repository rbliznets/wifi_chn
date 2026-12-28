/*!
    \file
    \brief Класс для подключения к WiFi роутеру.
    \authors Близнец Р.А. (r.bliznets@gmail.com)
    \version 0.0.0.1
    \date 10.09.2024
*/

#include "WiFiStation.h"
#include "esp_log.h"
#include "CTrace.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "CDateTimeSystem.h"
#ifdef CONFIG_WIFICHN_OTA
#include "tasks/COTATask.h"
#include <new>
#endif

static const char *TAG = "wifi";

WiFiStation *WiFiStation::theSingleInstance = nullptr;

WiFiStation::WiFiStation()
{
    std::memset(&m_wifi_config, 0, sizeof(m_wifi_config));
    m_wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
}

void WiFiStation::free()
{
    if (theSingleInstance == nullptr)
        return;
    if (!theSingleInstance->stop())
    {
        ESP_LOGW(TAG, "WiFi teardown deferred: call free() from the owner task");
        return;
    }
    delete theSingleInstance;
    theSingleInstance = nullptr;
}

void WiFiStation::event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        // Не вызываем esp_wifi_connect(), если идёт остановка
        if (!WiFiStation::Instance()->mStopping.load())
            esp_wifi_connect();
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE)
    {
        uint16_t ap_count = 0;
        wifi_ap_record_t *ap_list = nullptr;
        ESP_ERROR_CHECK(esp_wifi_scan_get_ap_num(&ap_count)); // Get number of APs found

        if (ap_count > 0)
        {
#ifdef CONFIG_SPIRAM
            ap_list = (wifi_ap_record_t *)heap_caps_malloc(sizeof(wifi_ap_record_t) * ap_count, MALLOC_CAP_SPIRAM);
#else
            ap_list = (wifi_ap_record_t *)heap_caps_malloc(sizeof(wifi_ap_record_t) * ap_count, MALLOC_CAP_DEFAULT);
#endif
            if (ap_list != nullptr)
                ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&ap_count, ap_list));
            else
                ap_count = 0;
        }
        if (WiFiStation::Instance()->mWiFiScanCallback != nullptr)
            WiFiStation::Instance()->mWiFiScanCallback(ap_list, ap_count);
        if (ap_list != nullptr)
            heap_caps_free(ap_list);
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        if (WiFiStation::Instance()->mSrcIP.exchange(0) != 0)
        {
            if (WiFiStation::Instance()->mConnectCallback != nullptr)
                WiFiStation::Instance()->mConnectCallback(nullptr);
        }
        else if (WiFiStation::Instance()->mConnecting && !WiFiStation::Instance()->mStopping.load())
        {
            esp_wifi_connect();
            if (WiFiStation::Instance()->mEventCallback != nullptr)
                WiFiStation::Instance()->mEventCallback(event_id, "connecting was failed");
            else
                ESP_LOGW(TAG, "connecting was failed");
        }
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        // ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        WiFiStation::Instance()->mSrcIP.store(event->ip_info.ip.addr);
#if (CONFIG_WIFICHN_SYNC_TIME == 1)
#if (CONFIG_LWIP_DHCP_GET_NTP_SRV == 1)
        esp_netif_sntp_start();
#else
        WiFiStation::Instance()->syncTime();
#endif
#endif
        if (WiFiStation::Instance()->mConnectCallback != nullptr)
            WiFiStation::Instance()->mConnectCallback(&event->ip_info.ip.addr);
    }
}

#ifdef CONFIG_WIFICHN_OTA
std::list<onWriteEvent *> WiFiStation::mWriteQueue; ///< Очередь обработчиков события записи HTTPS OTA во flash

// Вызвать все обработчики из очереди
void WiFiStation::writeEvent(bool lock)
{
    for (auto const &event : mWriteQueue)
    {
        event(lock);
    }
}

// Добавить обработчик события записи HTTPS OTA
void WiFiStation::addWriteEvent(onWriteEvent *event)
{
    mWriteQueue.push_back(event);
}

// Удалить обработчик события записи HTTPS OTA
void WiFiStation::removeWriteEvent(onWriteEvent *event)
{
    std::erase_if(mWriteQueue, [event](const auto &item)
                  { return item == event; });
}

bool WiFiStation::startOta(onOtaProgress *otaProgressCallback, const char *file, onOtaImageDesc *otaImageDesc)
{
    (void)otaImageDesc;
    std::lock_guard lock(mOtaMutex);
    if (mOTA != nullptr || mOtaStopping || file == nullptr)
        return false;

    auto *ota = new (std::nothrow) COTATask(this, file, otaProgressCallback);
    if (ota == nullptr || !ota->start())
    {
        delete ota;
        return false;
    }
    mOTA = ota;
    return true;
}

bool WiFiStation::stopOtaTask(bool stoppingStation)
{
    std::unique_lock lock(mOtaMutex);
    auto *ota = mOTA;
    if (ota != nullptr)
        ota->cancel();

    if (mOtaStopping || (ota != nullptr && ota->getTask() == xTaskGetCurrentTaskHandle()))
        return false;

    // ESP-IDF names the default event task "sys_evt" (no public task-handle API).
    // It must keep dispatching while OTA posts/drains events. WiFi stop also waits
    // for disconnect on that loop and deletes the loop, so never stop it in-place.
    if ((ota != nullptr || stoppingStation) && std::strcmp(pcTaskGetName(nullptr), "sys_evt") == 0)
        return false;

    if (ota == nullptr && !stoppingStation)
    {
        return false;
    }

    mOtaStopping = true;
    if (ota != nullptr)
    {
        // Callbacks may re-enter stop/free. Let them observe mOtaStopping and
        // return without joining; holding this mutex during wait would deadlock.
        lock.unlock();
        if (stoppingStation && mConnecting)
        {
            // Tear down the WiFi link immediately so blocked TLS/HTTP socket calls unblock promptly.
            mStopping.store(true);
            esp_wifi_disconnect();
        }
        ota->waitForExit();
        lock.lock();
        mOTA = nullptr;
        delete ota;
    }
    if (!stoppingStation)
        mOtaStopping = false;
    return true;
}

bool WiFiStation::stopOta()
{
    return stopOtaTask(false);
}
#endif

bool WiFiStation::start(onWiFiConnect *connectCallback, onWiFiEvent *eventCallback, const char *ssid, const char *password)
{
    // ВРЕМЕННАЯ ОТЛАДКА: в STA/OTA-фазе приманки не взводим (порча происходит в фазе
    // скана, а во время TLS-хендшейка каждый килобайт внутренней кучи на счету).
    mConnectCallback = connectCallback;
    mEventCallback = eventCallback;
    if (ssid != nullptr)
        strlcpy((char *)m_wifi_config.sta.ssid, ssid, sizeof(m_wifi_config.sta.ssid));
        // std::strncpy((char *)m_wifi_config.sta.ssid, ssid, sizeof(m_wifi_config.sta.ssid));
    if (password != nullptr)
        strlcpy((char *)m_wifi_config.sta.password, password, sizeof(m_wifi_config.sta.password));
        // std::strncpy((char *)m_wifi_config.sta.password, password, sizeof(m_wifi_config.sta.password));

    ESP_LOGI(TAG, "Connecting to SSID: %s", m_wifi_config.sta.ssid);

    // netif и default event loop создаются один раз при старте приложения (main.cpp)
    // и не удаляются: повторные вызовы вернут ESP_ERR_INVALID_STATE - это норма.
    esp_netif_init();
    esp_event_loop_create_default();
#if (CONFIG_WIFICHN_SYNC_TIME == 1) && (CONFIG_LWIP_DHCP_GET_NTP_SRV == 1)
    if (!CDateTimeSystem::isSync())
    {
        mStartSyncTime = true;
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        config.start = false;                     // start SNTP service explicitly (after connecting)
        config.server_from_dhcp = true;           // accept NTP offers from DHCP server, if any (need to enable *before* connecting)
        config.renew_servers_after_new_IP = true; // let esp-netif update configured SNTP server(s) after receiving DHCP lease
        config.index_of_first_server = 1;         // updates from server num 1, leaving server 0 (from DHCP) intact
        config.ip_event_to_renew = IP_EVENT_STA_GOT_IP;
        config.sync_cb = time_sync_notification_cb; // only if we need the notification function
        esp_netif_sntp_init(&config);
    }
#endif
    m_net_if = esp_netif_create_default_wifi_sta();
    // wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        nullptr,
                                                        nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        nullptr,
                                                        nullptr));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &m_wifi_config));
    mConnecting = true;
    ESP_ERROR_CHECK(esp_wifi_start());
    // ESP_LOGI(TAG, "wifi_init_sta finished.");
    return true;
}

bool WiFiStation::startScan(onWiFiScan *scanCallback)
{
    // dbg_canary_arm(); // ВРЕМЕННАЯ ОТЛАДКА: захватить область порчи до инициализации WiFi
    mWiFiScanCallback = scanCallback;

    esp_event_loop_create_default(); 
    // wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        WIFI_EVENT_SCAN_DONE,
                                                        &event_handler,
                                                        nullptr,
                                                        nullptr));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    wifi_scan_config_t scan_config = {};
    scan_config.ssid = nullptr;
    scan_config.bssid = nullptr;
    scan_config.channel = 0;
    scan_config.show_hidden = false;

    ESP_LOGI(TAG, "Starting Wi-Fi scan...");
    ESP_ERROR_CHECK(esp_wifi_scan_start(&scan_config, false));
    return true;
}

bool WiFiStation::stop()
{
#ifdef CONFIG_WIFICHN_OTA
    if (!stopOtaTask(true))
        return false;
#endif
    if (mConnecting)
    {
        mConnecting = false;
        mStopping.store(true); // Блокируем event_handler от вызова esp_wifi_connect()

        // Принудительно разрываем соединение, чтобы остановить внутренний retry ESP-IDF.
        // Повторный esp_wifi_connect() из event_handler уже заблокирован флагом mStopping,
        // поэтому обработчики можно не отключать заранее — иначе некому будет сбросить mSrcIP
        // по событию WIFI_EVENT_STA_DISCONNECTED.
        esp_wifi_disconnect();

        // Сбрасываем внутреннее состояние reconnect в ESP-IDF
        esp_wifi_restore();

        // Безопасно останавливаем WiFi
        esp_wifi_stop();

        for (int waited = 0; (mSrcIP.load() != 0) && (waited < 5000); waited += 10)
            vTaskDelay(pdMS_TO_TICKS(10));
        mSrcIP.store(0);

        // Отключаем обработчики после того, как соединение гарантированно разорвано
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler);

        // default event loop и esp_netif живут весь аптайм (созданы в main.cpp):
        // их удаление здесь гонялось с отложенными esp_event_post из WiFi-драйвера
        // (ppTask/таймеры ядра 1) и оставляло висячие регистрации.

#if (CONFIG_WIFICHN_SYNC_TIME == 1)
        // Если синхронизация времени не успела завершиться (time_sync_notification_cb
        // не вызывался), esp_netif_sntp остаётся инициализированным. Без этого деинита
        // повторный WiFiStation::start() в той же сессии получит от
        // esp_netif_sntp_init() ESP_ERR_INVALID_STATE (см. esp_netif_sntp.c) - ошибку,
        // которая нигде не проверяется, поэтому новая синхронизация молча не запустится.
        if (mStartSyncTime.exchange(false))
        {
            esp_netif_sntp_deinit();
        }
#endif
        esp_wifi_deinit();
        esp_netif_destroy_default_wifi(m_net_if);

        mStopping.store(false);
    }
    else
    {
        esp_wifi_stop();
        esp_wifi_deinit();
        esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &event_handler);
        // default event loop не удаляем (см. комментарий выше)
    }
    // dbg_canary_release(); // ВРЕМЕННАЯ ОТЛАДКА: вернуть память до пересоздания аудио
#ifdef CONFIG_WIFICHN_OTA
    std::lock_guard lock(mOtaMutex);
    mOtaStopping = false;
#endif
    return true;
}

uint16_t WiFiStation::initFromFile(const char *fileName)
{
    try
    {
        std::string str = "/spiffs/";
        str += fileName;
        std::ifstream f(str);
        json data = json::parse(f, nullptr, true, true);
        f.close();
        return initFromJson(data);
    }
    catch (...)
    {
        ESP_LOGW(TAG, "Failed to open file %s or parse", fileName);
        return 0xff;
    }
}

uint16_t WiFiStation::initFromJson(json &config)
{
    uint16_t res = 0;
    if (config.contains("ssid") && config["ssid"].is_string())
    {
        std::string str = config["ssid"].template get<std::string>();
        strlcpy((char *)m_wifi_config.sta.ssid, str.c_str(), sizeof(m_wifi_config.sta.ssid));
    }
    else
    {
        res |= 0x01;
    }
    if (config.contains("password") && config["password"].is_string())
    {
        std::string str = config["password"].template get<std::string>();
        strlcpy((char *)m_wifi_config.sta.password, str.c_str(), sizeof(m_wifi_config.sta.password));
    }
    else
    {
        res |= 0x02;
    }
    return res;
}

#if (CONFIG_WIFICHN_SYNC_TIME == 1)
void WiFiStation::time_sync_notification_cb(struct timeval *tv)
{
    ESP_LOGI(TAG, "Notification of a time synchronization event");
    if (!CDateTimeSystem::isSync())
        CDateTimeSystem::saveDateTime();
    if ((theSingleInstance != nullptr) && theSingleInstance->mStartSyncTime.exchange(false))
        esp_netif_sntp_deinit();
}

void WiFiStation::syncTime()
{
    // ESP_LOGI(TAG, "Initializing SNTP");
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.sync_cb = time_sync_notification_cb; // only if we need the notification function
    esp_netif_sntp_init(&config);

    esp_netif_sntp_start();
    mStartSyncTime = true;
}
#endif
