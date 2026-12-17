/*!
	\file
	\brief Класс для подключения к WiFi роутеру.
	\authors Близнец Р.А. (r.bliznets@gmail.com)
	\version 0.0.0.1
	\date 10.09.2024
*/

#pragma once

#include "stdint.h"
#include "sdkconfig.h"
#include "esp_wifi.h"
#include <cstring>

#include "freertos/FreeRTOS.h"
#include <fstream>
#include "CJsonType.h"
#include <filesystem>
#include <atomic>

#ifdef CONFIG_WIFICHN_OTA
#include "esp_app_desc.h"
#include "CWriteEvent.h"
#include <list>
#include <mutex>
#endif


/// Обработчик события подключения к WiFi.
/*
 *  \param[in] ip_addr - Указатель на IP адрес после подключения, если nullptr - подключение завершено.
 */
typedef void onWiFiConnect(uint32_t *ip_addr);

typedef void onWiFiEvent(uint16_t id, const char* message);

typedef void onWiFiScan(wifi_ap_record_t *ap_list, uint16_t ap_count);

#ifdef CONFIG_WIFICHN_OTA
typedef void onOtaProgress(uint16_t progress, int16_t status);
typedef void onOtaImageDesc(esp_app_desc_t& desc);
#endif

#if CONFIG_WIFICHN_OTA
class COTATask;
#endif

class WiFiStation
{
#if CONFIG_WIFICHN_OTA
	friend class COTATask;
#endif

	// Destruction is only via free(), after synchronous stop succeeds.
	~WiFiStation() = default;

protected:
	static WiFiStation *theSingleInstance; ///< Указатель на единственный экземпляр
#if (CONFIG_WIFICHN_SYNC_TIME == 1)
	std::atomic<bool> mStartSyncTime{false}; ///< Флаг запуска синхронизации времени

	/// Callback функция для синхронизации времени.
	/*
	 *  \param[in] tv - Указатель на структуру timeval (текущее время).
	 */
	static void time_sync_notification_cb(struct timeval *tv);
	/// Запуск синхронизации времени не из DHCP
	void syncTime();
#endif

	wifi_config_t m_wifi_config; ///< Структура WiFi конфигурации.
	wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

	/// Callback функция для обработки событий WiFi.
	static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

	onWiFiConnect *mConnectCallback = nullptr; ///< Событие на подсоединение/отсоединения к WiFi.
	onWiFiEvent *mEventCallback = nullptr;
	onWiFiScan* mWiFiScanCallback = nullptr;
	esp_netif_t *m_net_if;					   ///< esp_netif_object server

	std::atomic<uint32_t> mSrcIP{0};		///< IP адрес устройства.
	bool mConnecting = false;				///< Флаг подключения.
	std::atomic<bool> mStopping{false};		///< Флаг остановки — блокирует event_handler от вызова esp_wifi_connect().

#ifdef CONFIG_WIFICHN_OTA
	COTATask* mOTA = nullptr;
	std::mutex mOtaMutex;
	bool mOtaStopping = false; // Prevent registration/replacement during stop or WiFi teardown.
	bool stopOtaTask(bool stoppingStation);

	/// Очередь обработчиков события записи HTTPS OTA во flash (используется для приостановки радио на время закачки)
	static std::list<onWriteEvent *> mWriteQueue;
	/// @brief Вызвать все обработчики из очереди
	/// @param lock true - начало записи очередного блока, false - конец
	static void writeEvent(bool lock);
#endif

	/// Конструктор.
	WiFiStation();

public:
	/// Единственный экземпляр класса.
	/*!
	  \return Указатель на WiFiStation
	*/
	static WiFiStation *Instance()
	{
		if (theSingleInstance == nullptr)
			theSingleInstance = new WiFiStation();
		return theSingleInstance;
	};
	/// Stop and destroy the singleton from its owner task (serialize start/stop/free).
	/// With OTA enabled, calls from OTA or the default event task only request cancellation;
	/// the owner must call free() again after returning from the callback.
	static void free();

	/// Подключение к WiFi.
	/*
	* \return true - если работает, false - если нет.
	*/
	static inline bool isRun(){return (theSingleInstance != nullptr);}; 

	/// Подключение к WiFi.
	/*
	* \param[in] connectCallback - Указатель на функцию обработки события подключения к WiFi.
	* \return true - если подключение успешно, false - если не удалось подключиться.
	*/
	bool start(onWiFiConnect *connectCallback, onWiFiEvent* eventCallback = nullptr, const char* ssid = nullptr, const char* password = nullptr);

	bool startScan(onWiFiScan *scanCallback);

	/// Ядро задачи WiFi-драйвера (wifi_task_core_id) для следующей инициализации WiFi.
	/*
	* Значение уходит в esp_wifi_init() внутри start()/startScan(), поэтому задавать его нужно
	* до первого обращения к WiFi. Пока WiFi работает, ядро задачи не меняется; после
	* esp_wifi_deinit() (stop()) значение можно задать заново для следующей сессии.
	* \param[in] core - номер ядра (0 или 1); значения вне portNUM_PROCESSORS игнорируются.
	*/
	void setWifiTaskCore(int core)
	{
		if ((core >= 0) && (core < portNUM_PROCESSORS))
			cfg.wifi_task_core_id = core;
	}

	/// Отключение от WiFi.
	/*
	* \return true - если отключение успешно, false - если не удалось отключиться.
	*/
	// With OTA enabled, a call from the OTA/default event task cancels OTA but
	// returns false without tearing down WiFi. The owner must retry outside the callback.
	bool stop();
	
	inline bool isConnecting(){return mConnecting;};

	/// Настройки WiFi из файла.
	/*
	* \param[in] fileName - имя файла.
	*/
	uint16_t initFromFile(const char *fileName);
	/// Настройки WiFi из json.
	uint16_t initFromJson(json& config);

#ifdef CONFIG_WIFICHN_OTA
	bool startOta(onOtaProgress *otaProgressCallback, const char* file, onOtaImageDesc* otaImageDesc=nullptr);
	// Synchronous on the owner task. In the OTA/default event task, cancellation is
	// requested but false is returned; the owner must join via stopOta(), stop() or free().
	bool stopOta();

	/// @brief Добавить обработчик события записи HTTPS OTA (вызывается при начале/конце записи очередного блока во flash)
	/// @param event Указатель на функцию-обработчик
	static void addWriteEvent(onWriteEvent *event);

	/// @brief Удалить обработчик события записи HTTPS OTA
	/// @param event Указатель на функцию-обработчик
	static void removeWriteEvent(onWriteEvent *event);
#endif
};
