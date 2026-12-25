#pragma once

#include "config/device_config.h"
#include "display/bitmap_font.h"
#include "display/layout.h"
#include "state/hud_state.h"
#include "system/system_status.h"
#include "esp_err.h"
#include <cstdint>

namespace waze_hud {

class HudRenderer {
public:
  esp_err_t init();
  void render(const HudState &state, const DeviceSettings &settings,
              const SystemStatusSnapshot &systemStatus);
  bool animationActive() const { return clockActive_ || overspeedBorderActive_; }

private:
  void drawRegionCanvas(const Rect &region, void (*fn)(Canvas &, const Rect &, const HudState &,
                                                       const DeviceSettings &, const SystemStatusSnapshot &,
                                                       int64_t, bool));
  void renderOtaScreen(uint8_t pct);
  void renderStatusOverlay(const SystemStatusSnapshot &systemStatus, const DeviceSettings &settings);
  void renderOverspeedBorder(bool active, bool blinkOn);

  uint16_t *buffer_{nullptr};
  HudState previous_{};
  DeviceSettings previousSettings_{};
  SystemStatusSnapshot previousSystemStatus_{};
  int64_t renderedMinute_{INT64_MIN};
  uint8_t renderedOtaPct_{255};
  bool wasOtaActive_{false};
  bool wasNavMode_{false};
  bool clockActive_{false};
  bool overspeedBorderActive_{false};
  bool previousBlinkPhase_{false};
  bool firstFrame_{true};
};

} // namespace waze_hud
