/*!
	\file
	\brief Класс задачи для HTTPS OTA.
	\authors Близнец Р.А. (r.bliznets@gmail.com)
	\version 0.0.0.1
	\date 24.09.2025
*/

#pragma once

#include "sdkconfig.h"
#include "WiFiStation.h"

#include "CBaseTask.h"
#include "task_settings.h"
#include <atomic>
#include <string>

class COTATask : public CBaseTask
{
private:
	friend class WiFiStation;

	static void event_ota_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

	WiFiStation *const mParent;
	const std::string mPath;
	onOtaProgress *const mProgressCallback;
	onOtaImageDesc *const mImageDescCallback;
	std::atomic<bool> mCancel{false};
	std::atomic<int> mImageSize{0};
	int mProgress = -1; // Only accessed by the default event task.

	int16_t updateImage();
	void run() override;

	COTATask(WiFiStation *parent, const char *file, onOtaProgress *progress, onOtaImageDesc *imageDesc);
	bool start();
	void cancel() { mCancel.store(true); }
};
