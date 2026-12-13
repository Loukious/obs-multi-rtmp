#pragma once

struct config_data;
class QDockWidget;
class QWidget;

void TrackTikTokDockSize(QWidget* content, bool fitCompactWidth = false);

#ifdef TIKTOK_NATIVE_TESTING
void TrackTikTokDockSizeForTest(QDockWidget* dock, config_data* config, bool fitCompactWidth = false);
#endif
