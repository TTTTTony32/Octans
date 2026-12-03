#pragma once
#include "../include/octans_ui_api.h"
namespace octans_ui {
void RuntimeSample(const octans_device_view_t *devices, size_t count);
void RuntimeDisconnect();
void RuntimeClose();
void RuntimeOnThemeChanged(bool is_dark);
void ShowRuntimePage();
}
