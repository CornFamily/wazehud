#include "display/hud_renderer.h"

#include "assets/generated_assets.h"
#include "bluetooth/ble_transport.h"
#include "display/colors.h"
#include "display/display_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace waze_hud {
namespace {

constexpr char kTag[] = "DISPLAY";

// Bang mau CarHUD Dark Split-Dashboard
constexpr uint16_t kBgBlack = colors::rgb565(0, 0, 0);
constexpr uint16_t kDivider = colors::rgb565(42, 50, 62);
constexpr uint16_t kTrack   = colors::rgb565(58, 68, 82);
constexpr uint16_t kCyan    = colors::rgb565(0, 228, 255);
constexpr uint16_t kWhite   = colors::White;
constexpr uint16_t kMuted   = colors::rgb565(150, 160, 175);
constexpr uint16_t kRedSign = colors::rgb565(240, 28, 32);

// 7 Vung Dirty-Region chia khit man 320x240 (moi vung <= 16,335 px, vua khit buffer_ DMA)
constexpr Rect kRegLeftTop   {0,   0,   135, 89};
constexpr Rect kRegLeftMid   {0,   89,  135, 121};
constexpr Rect kRegLeftBot   {0,   210, 135, 30};
constexpr Rect kRegRightSpeed{135, 0,   105, 135};
constexpr Rect kRegRightLimit{240, 0,   80,  135};
constexpr Rect kRegRightAlert{135, 135, 185, 75};
constexpr Rect kRegRightBot  {135, 210, 185, 30};

bool hasSettingsChanged(const DeviceSettings &a, const DeviceSettings &b) {
  return a.brightness != b.brightness ||
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
         a.autoBrightness != b.autoBrightness ||
         a.invertColor != b.invertColor ||
         a.colorBgr != b.colorBgr ||
         a.backlightPin != b.backlightPin ||
         a.overspeedBorder != b.overspeedBorder ||
#endif
         a.theme != b.theme || a.showStreet != b.showStreet ||
         a.speedDisplayMode != b.speedDisplayMode ||
         a.mirrorHud != b.mirrorHud || a.rotateDisplay != b.rotateDisplay ||
         a.overspeedOffsetKmh != b.overspeedOffsetKmh ||
         a.speedOffsetKmh != b.speedOffsetKmh ||
         a.speedOffsetPercent != b.speedOffsetPercent ||
         a.revision != b.revision;
}

bool isOverspeedNow(const HudState &state, const DeviceSettings &settings) {
  if (state.overSpeed) return true;
  if (state.speedLimitKmh <= 0) return false;
  const int threshold = std::max(0, state.speedLimitKmh + static_cast<int>(settings.overspeedOffsetKmh));
  return adjustedSpeed(state.speedKmh, settings) > threshold;
}

int64_t localClockMillis(const HudState &state) {
  if (state.clockUnixSeconds <= 0) return INT64_MIN;
  const uint64_t nowMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
  const uint64_t elapsedMs = nowMs >= state.clockSyncMonotonicMs
      ? (nowMs - state.clockSyncMonotonicMs) : 0ULL;
  return state.clockUnixSeconds * 1000LL + static_cast<int64_t>(elapsedMs) +
         static_cast<int64_t>(state.timezoneOffsetMinutes) * 60000LL;
}

bool isNavViewActive(const HudState &state, const DeviceSettings &settings) {
  return state.connected && state.hasProducerState && state.navigationActive &&
         (settings.speedDisplayMode != SpeedDisplayMode::NoNavigation);
}

// ============================================================================
// THUAT TOAN LICH DUONG & LICH AM VIET NAM (CAN CHI, MUI GIO GMT+7)
// ============================================================================
struct LocalDateTime {
  bool valid{false};
  int year{2026}, month{12}, day{25}, hour{0}, minute{0};
  int jdn{0};
  int lunarDay{1}, lunarMonth{1}, lunarYear{2026};
};

void jdnToGregorian(int jdn, int &dd, int &mm, int &yy) {
  int a = jdn + 32044;
  int b = (4 * a + 3) / 146097;
  int c = a - (146097 * b) / 4;
  int d = (4 * c + 3) / 1461;
  int e = c - (1461 * d) / 4;
  int m = (5 * e + 2) / 153;
  dd = e - (153 * m + 2) / 5 + 1;
  mm = m + 3 - 12 * (m / 10);
  yy = 100 * b + d - 4800 + (m / 10);
}

int gregorianToJdn(int dd, int mm, int yy) {
  int a = (14 - mm) / 12;
  int y = yy + 4800 - a;
  int m = mm + 12 * a - 3;
  return dd + (153 * m + 2) / 5 + 365 * y + y / 4 - y / 100 + y / 400 - 32045;
}

int newMoonDay(int k) {
  constexpr double kPi = 3.14159265358979323846;
  constexpr double dr = kPi / 180.0;
  const double T = k / 1236.85;
  const double T2 = T * T;
  double Jd1 = 2415020.75933 + 29.53058868 * k + 0.0001178 * T2 - 0.000000155 * T2 * T;
  Jd1 += 0.00033 * std::sin((166.56 + 132.87 * T - 0.009173 * T2) * dr);
  const double M = 359.2242 + 29.10535608 * k - 0.0000333 * T2;
  const double Mpr = 306.0253 + 385.81691806 * k + 0.0107306 * T2;
  const double F = 21.2964 + 390.67050646 * k - 0.0016528 * T2;
  double C1 = (0.1734 - 0.000393 * T) * std::sin(M * dr) + 0.0021 * std::sin(2 * M * dr);
  C1 -= 0.4068 * std::sin(Mpr * dr) - 0.0161 * std::sin(2 * Mpr * dr);
  C1 -= 0.0004 * std::sin(3 * Mpr * dr);
  C1 += 0.0104 * std::sin(2 * F * dr) - 0.0051 * std::sin((M + Mpr) * dr);
  C1 -= 0.0074 * std::sin((M - Mpr) * dr) + 0.0004 * std::sin((2 * F + M) * dr);
  C1 -= 0.0004 * std::sin((2 * F - M) * dr) + 0.0006 * std::sin((2 * F + Mpr) * dr);
  C1 += 0.0010 * std::sin((2 * F - Mpr) * dr) + 0.0005 * std::sin((2 * Mpr + M) * dr);
  return static_cast<int>(std::floor(Jd1 + C1 + 0.5 + 7.0 / 24.0));
}

int sunLongitudeSector(int jdn) {
  constexpr double kPi = 3.14159265358979323846;
  constexpr double dr = kPi / 180.0;
  const double T = (jdn - 2451545.5 - 7.0 / 24.0) / 36525.0;
  const double M = 357.52910 + 35999.05030 * T - 0.0001559 * T * T;
  const double L0 = 280.46645 + 36000.76983 * T + 0.0003032 * T * T;
  const double DL = (1.914600 - 0.004817 * T) * std::sin(M * dr) +
                    0.019993 * std::sin(2 * M * dr) + 0.000290 * std::sin(3 * M * dr);
  double L = (L0 + DL - 0.00569) * dr;
  L = L - kPi * 2.0 * std::floor(L / (kPi * 2.0));
  return static_cast<int>(std::floor(L / kPi * 6.0));
}

int lunarMonth11(int yy) {
  const int off = gregorianToJdn(31, 12, yy) - 2415021;
  const int k = static_cast<int>(std::floor(off / 29.530588853));
  int nm = newMoonDay(k);
  if (sunLongitudeSector(nm) >= 9) nm = newMoonDay(k - 1);
  return nm;
}

int leapMonthOffset(int a11) {
  const int k = static_cast<int>(std::floor((a11 - 2415021.076998695) / 29.530588853 + 0.5));
  int last = 0;
  int i = 1;
  int arc = sunLongitudeSector(newMoonDay(k + i));
  do {
    last = arc;
    ++i;
    arc = sunLongitudeSector(newMoonDay(k + i));
  } while (arc != last && i < 14);
  return i - 1;
}

LocalDateTime decodeDateTime(int64_t localMs) {
  LocalDateTime dt{};
  if (localMs == INT64_MIN) return dt;
  const int64_t totalMinutes = localMs / 60000LL;
  int64_t daysSince1970 = totalMinutes / 1440LL;
  int remMin = static_cast<int>(totalMinutes % 1440LL);
  if (remMin < 0) { remMin += 1440; --daysSince1970; }

  dt.valid = true;
  dt.hour = remMin / 60;
  dt.minute = remMin % 60;
  dt.jdn = static_cast<int>(daysSince1970) + 2440588;
  jdnToGregorian(dt.jdn, dt.day, dt.month, dt.year);

  const int k = static_cast<int>(std::floor((dt.jdn - 2415021.076998695) / 29.530588853));
  int monthStart = newMoonDay(k + 1);
  if (monthStart > dt.jdn) monthStart = newMoonDay(k);

  int a11 = lunarMonth11(dt.year);
  int b11 = a11;
  if (a11 >= monthStart) {
    dt.lunarYear = dt.year;
    a11 = lunarMonth11(dt.year - 1);
  } else {
    dt.lunarYear = dt.year + 1;
    b11 = lunarMonth11(dt.year + 1);
  }
  dt.lunarDay = dt.jdn - monthStart + 1;
  const int diff = static_cast<int>(std::floor((monthStart - a11) / 29.0));
  dt.lunarMonth = diff + 11;
  if (b11 - a11 > 365) {
    const int leapOff = leapMonthOffset(a11);
    if (diff >= leapOff) dt.lunarMonth = diff + 10;
  }
  if (dt.lunarMonth > 12) dt.lunarMonth -= 12;
  if (dt.lunarMonth >= 11 && diff < 4) dt.lunarYear -= 1;
  return dt;
}

const char *weekdayVietnamese(int jdn) {
  static const char *const kDays[7] = {
      "THỨ HAI", "THỨ BA", "THỨ TƯ", "THỨ NĂM", "THỨ SÁU", "THỨ BẢY", "CHỦ NHẬT"};
  int idx = jdn % 7;
  if (idx < 0) idx += 7;
  return kDays[idx];
}

void formatCanChiYear(int lunarYear, char *out, std::size_t cap) {
  static const char *const kCan[10] = {
      "Giáp", "Ất", "Bính", "Đinh", "Mậu", "Kỷ", "Canh", "Tân", "Nhâm", "Quý"};
  static const char *const kChi[12] = {
      "Tý", "Sửu", "Dần", "Mão", "Thìn", "Tỵ", "Ngọ", "Mùi", "Thân", "Dậu", "Tuất", "Hợi"};
  const int canIdx = ((lunarYear + 6) % 10 + 10) % 10;
  const int chiIdx = ((lunarYear + 8) % 12 + 12) % 12;
  std::snprintf(out, cap, "%s %s", kCan[canIdx], kChi[chiIdx]);
}

// ============================================================================
// BO VE DO HOA BO SUNG: PHONG DAI FONT 4BPP BILINEAR & HINH TRON KHU RANG CUA
// ============================================================================
uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t alpha) {
  if (alpha == 0) return bg;
  if (alpha >= 250) return fg;
  const uint32_t br = (bg >> 11) & 0x1FU, bg_g = (bg >> 5) & 0x3FU, bb = bg & 0x1FU;
  const uint32_t fr = (fg >> 11) & 0x1FU, fg_g = (fg >> 5) & 0x3FU, fb = fg & 0x1FU;
  const uint32_t r = (fr * alpha + br * (255U - alpha)) / 255U;
  const uint32_t g = (fg_g * alpha + bg_g * (255U - alpha)) / 255U;
  const uint32_t b = (fb * alpha + bb * (255U - alpha)) / 255U;
  return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

void drawDiscAA(uint16_t *buf, int bw, int bh, float cx, float cy, float r, uint16_t color) {
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 1.0f)));
  const int x1 = std::min(bw - 1, static_cast<int>(std::ceil(cx + r + 1.0f)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 1.0f)));
  const int y1 = std::min(bh - 1, static_cast<int>(std::ceil(cy + r + 1.0f)));
  for (int py = y0; py <= y1; ++py) {
    const float dy = static_cast<float>(py) - cy;
    for (int px = x0; px <= x1; ++px) {
      const float dx = static_cast<float>(px) - cx;
      const float cov = r + 0.5f - std::sqrt(dx * dx + dy * dy);
      if (cov >= 1.0f) buf[py * bw + px] = color;
      else if (cov > 0.0f) {
        buf[py * bw + px] = blend565(buf[py * bw + px], color, static_cast<uint8_t>(cov * 255.0f));
      }
    }
  }
}

const assets::FontGlyph *findGlyph(const assets::BitmapFont &font, uint32_t cp) {
  for (std::size_t i = 0; i < font.glyphCount; ++i) {
    if (font.glyphs[i].codepoint == cp) return &font.glyphs[i];
  }
  return nullptr;
}

uint8_t sampleGlyphNibble(const assets::BitmapFont &font, const assets::FontGlyph &g, int ix, int iy) {
  if (ix < 0 || iy < 0 || ix >= g.width || iy >= g.height) return 0;
  const uint32_t idx = static_cast<uint32_t>(iy) * g.width + static_cast<uint32_t>(ix);
  const uint8_t byte = font.bitmap4bpp[g.bitmapOffset + (idx >> 1U)];
  const uint8_t nib = (idx & 1U) ? (byte & 0x0FU) : (byte >> 4U);
  return static_cast<uint8_t>(nib * 17U);
}

int measureScaledDigits(const char *ascii, const assets::BitmapFont &font, float scale) {
  int w = 0;
  for (int i = 0; ascii[i] != '\0'; ++i) {
    if (const auto *g = findGlyph(font, static_cast<uint8_t>(ascii[i]))) {
      w += static_cast<int>(std::lround(g->advance * scale));
    }
  }
  return w;
}

void drawScaledDigits(uint16_t *buf, int bw, int bh, int x, int y, const char *ascii,
                      const assets::BitmapFont &font, float scale, uint16_t color, bool centered) {
  int penX = centered ? (x - measureScaledDigits(ascii, font, scale) / 2) : x;
  for (int i = 0; ascii[i] != '\0'; ++i) {
    const auto *g = findGlyph(font, static_cast<uint8_t>(ascii[i]));
    if (!g) continue;
    if (g->width > 0 && g->height > 0) {
      const int dstX = penX + static_cast<int>(std::lround(g->xOffset * scale));
      const int dstY = y + static_cast<int>(std::lround(g->yOffset * scale));
      const int dstW = std::max(1, static_cast<int>(std::lround(g->width * scale)));
      const int dstH = std::max(1, static_cast<int>(std::lround(g->height * scale)));
      for (int dy = 0; dy < dstH; ++dy) {
        const int py = dstY + dy;
        if (py < 0 || py >= bh) continue;
        const float sy = ((dy + 0.5f) / scale) - 0.5f;
        const int iy0 = static_cast<int>(std::floor(sy));
        const float fy = sy - iy0;
        for (int dx = 0; dx < dstW; ++dx) {
          const int px = dstX + dx;
          if (px < 0 || px >= bw) continue;
          const float sx = ((dx + 0.5f) / scale) - 0.5f;
          const int ix0 = static_cast<int>(std::floor(sx));
          const float fx = sx - ix0;
          const float a00 = sampleGlyphNibble(font, *g, ix0, iy0);
          const float a10 = sampleGlyphNibble(font, *g, ix0 + 1, iy0);
          const float a01 = sampleGlyphNibble(font, *g, ix0, iy0 + 1);
          const float a11 = sampleGlyphNibble(font, *g, ix0 + 1, iy0 + 1);
          const float a0 = a00 + (a10 - a00) * fx;
          const float a1 = a01 + (a11 - a01) * fx;
          const uint8_t alpha = static_cast<uint8_t>(std::clamp(a0 + (a1 - a0) * fy, 0.0f, 255.0f));
          if (alpha > 4) buf[py * bw + px] = blend565(buf[py * bw + px], color, alpha);
        }
      }
    }
    penX += static_cast<int>(std::lround(g->advance * scale));
  }
}

// ============================================================================
// TRA CUU ICON HUONG RE & 75 BIEN BAO MAU GOC CUA WAZEMOD
// ============================================================================
const assets::AlphaMask *maneuverMaskFor(Maneuver m) {
  switch (m) {
  case Maneuver::Continue: return &assets::kManeuverContinue;
  case Maneuver::Left:
  case Maneuver::SlightLeft:
  case Maneuver::SharpLeft: return &assets::kManeuverLeft;
  case Maneuver::Right:
  case Maneuver::SlightRight:
  case Maneuver::SharpRight: return &assets::kManeuverRight;
  case Maneuver::UTurn: return &assets::kManeuverUTurn;
  case Maneuver::Roundabout: return &assets::kManeuverRoundabout;
  case Maneuver::RoundaboutLeft: return &assets::kManeuverRoundaboutLeft;
  case Maneuver::RoundaboutRight: return &assets::kManeuverRoundaboutRight;
  case Maneuver::RoundaboutStraight: return &assets::kManeuverRoundaboutStraight;
  case Maneuver::RoundaboutUTurn: return &assets::kManeuverRoundaboutUTurn;
  case Maneuver::KeepLeft:
  case Maneuver::ExitLeft: return &assets::kManeuverExitLeft;
  case Maneuver::KeepRight:
  case Maneuver::ExitRight: return &assets::kManeuverExitRight;
  case Maneuver::Arrive: return &assets::kManeuverArrive;
  default: return &assets::kManeuverContinue;
  }
}

const assets::ColorBitmap *alertBitmapSmall(const AlertState &alert) {
  if (alert.kind == AlertKind::None) return nullptr;
  if (alert.kind == AlertKind::SpeedDrop && alert.valueKmh > 0) {
    for (std::size_t i = 0; i < assets::kSpeedLimitAssetCount; ++i) {
      if (assets::kSpeedLimitAssets[i].value == alert.valueKmh) {
        return assets::kSpeedLimitAssets[i].alertSmall;
      }
    }
  }
  if (alert.kind == AlertKind::TrafficJam) {
    if (alert.trafficSeverity == 1) return &assets::kAlertTrafficJam1Small;
    if (alert.trafficSeverity == 2) return &assets::kAlertTrafficJam2Small;
    if (alert.trafficSeverity >= 4) return &assets::kAlertTrafficJam4Small;
    return &assets::kAlertTrafficJamSmall;
  }
  const uint8_t code = static_cast<uint8_t>(alert.kind);
  for (std::size_t i = 0; i < assets::kAlertAssetCount; ++i) {
    if (assets::kAlertAssets[i].code == code) return assets::kAlertAssets[i].small;
  }
  return &assets::kAlertHazardSmall;
}

int collectTop3Alerts(const HudState &state, AlertState out[3]) {
  int count = 0;
  if (state.noPassingZone && state.noPassingRemainingM > 0) {
    out[count++] = AlertState{AlertKind::NoPassing, state.noPassingRemainingM, 0, 0, -1};
  }
  for (uint8_t i = 0; i < state.upcomingAlertCount && count < 3; ++i) {
    const AlertState &cand = state.upcomingAlerts[i];
    if (cand.kind == AlertKind::None) continue;
    if (count > 0 && out[0].kind == AlertKind::NoPassing && cand.kind == AlertKind::NoPassing) continue;
    out[count++] = cand;
  }
  if (count == 0 && state.nearestAlert.kind != AlertKind::None) {
    out[count++] = state.nearestAlert;
  }
  return count;
}

void drawBleIcon(Canvas &canvas, int x, int y, uint16_t col) {
  canvas.line(x + 3, y, x + 3, y + 10, col, 1);
  canvas.line(x + 3, y, x + 6, y + 3, col, 1);
  canvas.line(x + 6, y + 3, x, y + 8, col, 1);
  canvas.line(x, y + 2, x + 6, y + 7, col, 1);
  canvas.line(x + 6, y + 7, x + 3, y + 10, col, 1);
}

// ============================================================================
// CAC HAM VE 7 VUNG TREN MAN HINH 320x240
// ============================================================================

// 1. Vung Trai - Tren (135 x 89): TH1 Lich Am-Duong | TH2 Ten duong re + Mui ten Cyan + Met
void paintLeftTop(Canvas &canvas, const Rect &reg, const HudState &state,
                  const DeviceSettings &settings, const SystemStatusSnapshot &,
                  int64_t clockMs, bool) {
  canvas.clear(kBgBlack);
  canvas.fillRect(reg.width - 1, 0, 1, reg.height, kDivider);
  canvas.fillRect(6, reg.height - 1, reg.width - 12, 1, kDivider);
  canvas.fillRect(34, reg.height - 2, 66, 2, kWhite); // Duong sang chan troi

  if (!isNavViewActive(state, settings)) {
    const LocalDateTime dt = decodeDateTime(clockMs);
    if (dt.valid) {
      char solar[16], lunar[36], canchi[20];
      std::snprintf(solar, sizeof(solar), "%02d/%02d/%04d", dt.day, dt.month, dt.year);
      formatCanChiYear(dt.lunarYear, canchi, sizeof(canchi));
      std::snprintf(lunar, sizeof(lunar), "%02d/%02d ÂL - %s", dt.lunarDay, dt.lunarMonth, canchi);

      canvas.fontText(0, 8, weekdayVietnamese(dt.jdn), assets::kTextMedium, kCyan, reg.width - 2, true);
      canvas.fontText(0, 34, solar, assets::kTextMedium, kWhite, reg.width - 2, true);
      canvas.fontText(0, 60, lunar, assets::kTextSmall, kMuted, reg.width - 2, true);
    } else {
      canvas.fontText(0, 14, "WAZEHUD", assets::kTextMedium, kCyan, reg.width - 2, true);
      canvas.fontText(0, 44, state.connected ? "ĐỒNG BỘ GIỜ..." : "CHỜ KẾT NỐI",
                      assets::kTextSmall, kWhite, reg.width - 2, true);
    }
    return;
  }

  // TH2: Dang dan duong
  const char *topRoad = state.nextStreet[0] != '\0' ? state.nextStreet.data()
                      : (state.currentStreet[0] != '\0' ? state.currentStreet.data() : "Đang dẫn đường");
  canvas.fontText(6, 6, topRoad, assets::kTextSmall, kWhite, reg.width - 10, false);

  if (const auto *mask = maneuverMaskFor(state.maneuver)) {
    const int iconY = 28 + std::max(0, (52 - static_cast<int>(mask->height)) / 2);
    canvas.alphaMask(4, iconY, *mask, kCyan);
  }

  char distNum[16];
  const char *unit = "m";
  const int dM = std::max(0, state.maneuverDistanceM);
  if (dM >= 1000) {
    std::snprintf(distNum, sizeof(distNum), "%.1f", dM / 1000.0f);
    unit = "km";
  } else {
    std::snprintf(distNum, sizeof(distNum), "%d", dM);
  }
  const int numW = canvas.fontTextWidth(distNum, assets::kNumberMedium);
  canvas.fontText(52, 38, distNum, assets::kNumberMedium, kCyan, 68, false);
  canvas.fontText(std::min(reg.width - 22, 54 + numW), 54, unit, assets::kTextSmall, kCyan, 22, false);
}

// 2. Vung Trai - Giua (135 x 121): TH1 Dong ho lon | TH2 Lan duong phoi canh 3D + km & ETA
void paintLeftMid(Canvas &canvas, const Rect &reg, const HudState &state,
                  const DeviceSettings &settings, const SystemStatusSnapshot &,
                  int64_t clockMs, bool) {
  canvas.clear(kBgBlack);
  canvas.fillRect(reg.width - 1, 0, 1, reg.height, kDivider);

  if (!isNavViewActive(state, settings)) {
    const LocalDateTime dt = decodeDateTime(clockMs);
    char hh[4] = "--", mm[4] = "--";
    if (dt.valid) {
      std::snprintf(hh, sizeof(hh), "%02d", dt.hour);
      std::snprintf(mm, sizeof(mm), "%02d", dt.minute);
    }
    uint16_t *raw = reinterpret_cast<uint16_t *>(&canvas); // Khong dung; dung truc tiep tren buffer
    (void)raw;
    // Ve gio va phut bang font lon + dau hai cham o tam X = 67
    canvas.fontText(4, 18, hh, assets::kNumberLarge, kWhite, 58, true);
    canvas.fillCircle(67, 36, 3, kWhite);
    canvas.fillCircle(67, 54, 3, kWhite);
    canvas.fontText(72, 18, mm, assets::kNumberLarge, kWhite, 58, true);

    const uint16_t bleCol = state.connected ? kCyan : kMuted;
    drawBleIcon(canvas, 20, 92, bleCol);
    canvas.fontText(32, 90, state.connected ? "WazeMod BLE" : "Đang chờ BLE",
                    assets::kTextSmall, bleCol, 98, false);
    return;
  }

  // TH2: Ve Lan duong phoi canh 3D (Perspective Trapezoid Lanes)
  int lanes = (state.laneCount >= 2) ? std::min<int>(state.laneCount, 5) : 3;
  const int yTop = 8, yBot = 88;
  const float cx = 67.0f, topSpan = 46.0f, botSpan = 120.0f;

  for (int i = 0; i <= lanes; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(lanes) - 0.5f;
    const int xT = static_cast<int>(std::lround(cx + t * topSpan));
    const int xB = static_cast<int>(std::lround(cx + t * botSpan));
    if (i == 0 || i == lanes) {
      canvas.line(xT, yTop, xB, yBot, kMuted, 2);
    } else {
      for (int s = 0; s < 4; ++s) {
        const float u0 = s * 0.27f, u1 = std::min(1.0f, u0 + 0.15f);
        canvas.line(xT + static_cast<int>((xB - xT) * u0), yTop + static_cast<int>((yBot - yTop) * u0),
                    xT + static_cast<int>((xB - xT) * u1), yTop + static_cast<int>((yBot - yTop) * u1),
                    kMuted, 1);
      }
    }
  }

  for (int i = 0; i < lanes; ++i) {
    bool rec = false;
    int turnDir = 0; // -1: trai, 0: thang, +1: phai
    if (state.laneCount >= 2 && i < state.laneCount) {
      const LaneState &ls = state.lanes[i];
      rec = (ls.selectedMask != 0);
      const uint8_t mask = rec ? ls.selectedMask : ls.directionMask;
      if (mask & ((1U << 1) | (1U << 2) | (1U << 3) | (1U << 7))) turnDir = -1;
      else if (mask & ((1U << 4) | (1U << 5) | (1U << 6))) turnDir = 1;
    } else {
      // Fallback theo huong re chinh khi Waze chua day chi tiet lan
      if ((state.maneuver == Maneuver::Right || state.maneuver == Maneuver::SlightRight) && i == lanes - 1) {
        rec = true; turnDir = 1;
      } else if ((state.maneuver == Maneuver::Left || state.maneuver == Maneuver::UTurn) && i == 0) {
        rec = true; turnDir = -1;
      } else if (i == lanes / 2 && state.maneuver == Maneuver::Continue) {
        rec = true; turnDir = 0;
      }
    }

    const uint16_t col = rec ? kCyan : kWhite;
    const float tc = (static_cast<float>(i) + 0.5f) / static_cast<float>(lanes) - 0.5f;
    const int xAT = static_cast<int>(std::lround(cx + tc * (topSpan + 18.0f)));
    const int xAB = static_cast<int>(std::lround(cx + tc * (botSpan - 12.0f)));

    if (rec && turnDir != 0) {
      canvas.line(xAB, 83, xAT, 42, col, 3);
      const int tipX = xAT + (turnDir > 0 ? 13 : -13);
      canvas.line(xAT, 42, tipX, 36, col, 3);
      canvas.alphaMask(tipX - 6, 30,
                       turnDir > 0 ? assets::kLaneArrowHeadRight : assets::kLaneArrowHeadLeft, col);
    } else {
      canvas.line(xAB, 83, xAT, 34, col, rec ? 3 : 2);
      canvas.alphaMask(xAT - static_cast<int>(assets::kLaneArrowHeadUp.width) / 2,
                       30 - static_cast<int>(assets::kLaneArrowHeadUp.height) / 2,
                       assets::kLaneArrowHeadUp, col);
    }
  }

  // Quang duong con lai + ETA
  char remBuf[16], etaBuf[16];
  if (state.remainingKm >= 1.0f) std::snprintf(remBuf, sizeof(remBuf), "%.1f km", state.remainingKm);
  else std::snprintf(remBuf, sizeof(remBuf), "%d m", std::max(0, state.remainingMeters));
  std::snprintf(etaBuf, sizeof(etaBuf), "ETA %s", state.eta[0] ? state.eta.data() : "--:--");

  canvas.fontText(6, 98, remBuf, assets::kTextSmall, kWhite, 58, false);
  canvas.fontText(64, 98, etaBuf, assets::kTextSmall, kWhite, 68, false);
}

// 3. Vung Trai - Day (135 x 30): Ghim Cyan + Ten duong hien tai
void paintLeftBot(Canvas &canvas, const Rect &reg, const HudState &state,
                  const DeviceSettings &settings, const SystemStatusSnapshot &,
                  int64_t, bool) {
  canvas.clear(kBgBlack);
  canvas.fillRect(0, 0, reg.width, 1, kDivider);
  canvas.fillRect(reg.width - 1, 0, 1, reg.height, kDivider);

  canvas.fillCircle(11, 14, 4, kCyan);
  canvas.triangle(7, 15, 15, 15, 11, 22, kCyan);
  canvas.fillCircle(11, 14, 1, kBgBlack);

  const char *road = (!settings.showStreet) ? "WazeHUD BLE"
                   : (state.currentStreet[0] != '\0' ? state.currentStreet.data() : "Đang định vị...");
  canvas.fontText(20, 7, road, assets::kTextSmall, kWhite, reg.width - 24, false);
}

// 4. Vung Phai - Canh bao 3 o (185 x 75): 3 Bien bao mau goc WazeMod
void paintRightAlerts(Canvas &canvas, const Rect &reg, const HudState &state,
                      const DeviceSettings &, const SystemStatusSnapshot &,
                      int64_t, bool) {
  canvas.clear(kBgBlack);
  canvas.fillRect(61, 6, 1, reg.height - 12, kDivider);
  canvas.fillRect(123, 6, 1, reg.height - 12, kDivider);

  AlertState slots[3]{};
  const int count = collectTop3Alerts(state, slots);
  const int cellX[3] = {0, 62, 124};
  const int cellW = 60;

  for (int i = 0; i < count && i < 3; ++i) {
    if (const auto *bmp = alertBitmapSmall(slots[i])) {
      const int ix = cellX[i] + (cellW - static_cast<int>(bmp->width)) / 2;
      const int iy = std::max(2, 24 - static_cast<int>(bmp->height) / 2);
      canvas.colorBitmap(ix, iy, *bmp);
    }
    if (slots[i].distanceM >= 0) {
      char dbuf[16];
      if (slots[i].distanceM >= 1000) {
        std::snprintf(dbuf, sizeof(dbuf), "%.1f km", slots[i].distanceM / 1000.0f);
      } else {
        std::snprintf(dbuf, sizeof(dbuf), "%d m", slots[i].distanceM);
      }
      canvas.fontText(cellX[i], 52, dbuf, assets::kTextSmall, kWhite, cellW, true);
    }
  }
}

// 5. Vung Phai - Day Toi Gian (185 x 30): BLE SYNC + Dong ho nho khi dang dan duong
void paintRightBot(Canvas &canvas, const Rect &reg, const HudState &state,
                   const DeviceSettings &settings, const SystemStatusSnapshot &,
                   int64_t clockMs, bool) {
  canvas.clear(kBgBlack);
  canvas.fillRect(0, 0, reg.width, 1, kDivider);

  if (isNavViewActive(state, settings)) {
    const uint16_t syncCol = state.connected ? kCyan : kMuted;
    drawBleIcon(canvas, 8, 9, syncCol);
    canvas.fontText(20, 7, state.connected ? "BLE SYNC" : "NO BLE",
                    assets::kTextSmall, syncCol, 95, false);

    const LocalDateTime dt = decodeDateTime(clockMs);
    if (dt.valid) {
      char cbuf[8];
      std::snprintf(cbuf, sizeof(cbuf), "%02d:%02d", dt.hour, dt.minute);
      canvas.fontText(reg.width - 54, 7, cbuf, assets::kTextSmall, kWhite, 50, true);
    }
  }
}

} // namespace

esp_err_t HudRenderer::init() {
  if (!buffer_) {
    buffer_ = static_cast<uint16_t *>(
        heap_caps_malloc(layout::MaxRegionPixels * sizeof(uint16_t), MALLOC_CAP_8BIT));
  }
  return buffer_ ? ESP_OK : ESP_ERR_NO_MEM;
}

void HudRenderer::drawRegionCanvas(
    const Rect &region,
    void (*fn)(Canvas &, const Rect &, const HudState &, const DeviceSettings &,
               const SystemStatusSnapshot &, int64_t, bool)) {
  if (!buffer_) return;
  Canvas canvas(buffer_, region.width, region.height);
  fn(canvas, region, previous_, previousSettings_, previousSystemStatus_, renderedMinute_ * 60000LL,
     previousBlinkPhase_);
  (void)DisplayDriver::instance().drawRegion(region, buffer_);
}

void HudRenderer::renderOtaScreen(uint8_t pct) {
  for (int strip = 0; strip < 4; ++strip) {
    const Rect band{0, static_cast<int16_t>(strip * 60), 320, 60};
    Canvas canvas(buffer_, band.width, band.height);
    canvas.clear(kBgBlack);
    canvas.setTranslation(0, -band.y);

    canvas.fontText(0, 42, "ĐANG NẠP FIRMWARE BLE", assets::kTextMedium, kCyan, 320, true);
    char pbuf[12];
    std::snprintf(pbuf, sizeof(pbuf), "%u%%", pct);
    canvas.fontText(0, 88, pbuf, assets::kNumberLarge, kWhite, 320, true);

    canvas.fillRect(40, 166, 240, 14, kTrack);
    const int fillW = (240 * static_cast<int>(pct)) / 100;
    if (fillW > 0) canvas.fillRect(40, 166, fillW, 14, kCyan);
    (void)DisplayDriver::instance().drawRegion(band, buffer_);
  }
}

void HudRenderer::renderStatusOverlay(const SystemStatusSnapshot &status,
                                      const DeviceSettings &) {
  for (int strip = 0; strip < 4; ++strip) {
    const Rect band{0, static_cast<int16_t>(strip * 60), 320, 60};
    Canvas canvas(buffer_, band.width, band.height);
    canvas.clear(kBgBlack);
    canvas.setTranslation(0, -band.y);
    canvas.fontText(0, 36, "TRẠNG THÁI WAZEHUD BLE", assets::kTextMedium, kCyan, 320, true);
    char line[48];
    if (status.bleConnected) {
      std::snprintf(line, sizeof(line), "Đã kết nối BLE (%d dBm)", static_cast<int>(status.bleRssiDbm));
    } else {
      std::snprintf(line, sizeof(line), "Đang chờ kết nối WazeMod...");
    }
    canvas.fontText(0, 96, line, assets::kTextMedium, kWhite, 320, true);
    canvas.fontText(0, 152, "Hỗ trợ cập nhật .BIN qua BLE OTA", assets::kTextSmall, kMuted, 320, true);
    (void)DisplayDriver::instance().drawRegion(band, buffer_);
  }
}

void HudRenderer::renderOverspeedBorder(bool active, bool blinkOn) {
  const uint16_t col = (active && blinkOn) ? kRedSign : kBgBlack;
  std::fill(buffer_, buffer_ + 320 * 3, col);
  (void)DisplayDriver::instance().drawRegion(Rect{0, 0, 320, 3}, buffer_);
  (void)DisplayDriver::instance().drawRegion(Rect{0, 237, 320, 3}, buffer_);
  (void)DisplayDriver::instance().drawRegion(Rect{0, 3, 3, 234}, buffer_);
  (void)DisplayDriver::instance().drawRegion(Rect{317, 3, 3, 234}, buffer_);
}

void HudRenderer::render(const HudState &state, const DeviceSettings &settings,
                         const SystemStatusSnapshot &systemStatus) {
  if (!buffer_ || !DisplayDriver::instance().ready()) return;

  // 1. Cap nhat cau hinh phan cung LCD neu thay doi tu WazeMod
  if (firstFrame_ || hasSettingsChanged(settings, previousSettings_)) {
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
    (void)DisplayDriver::instance().setBacklightPin(settings.backlightPin);
    (void)DisplayDriver::instance().setInvertColor(settings.invertColor);
    (void)DisplayDriver::instance().setColorBgr(settings.colorBgr);
#endif
    (void)DisplayDriver::instance().setOrientation(settings.mirrorHud, settings.rotateDisplay);
    (void)DisplayDriver::instance().setBrightness(settings.brightness);
  }

  // 2. Uu tien hien man hinh tien trinh BLE OTA khi dang nap file .bin
  if (BleTransport::instance().otaActive()) {
    const uint8_t pct = BleTransport::instance().otaProgress();
    if (!wasOtaActive_ || pct != renderedOtaPct_) {
      renderOtaScreen(pct);
      wasOtaActive_ = true;
      renderedOtaPct_ = pct;
    }
    return;
  }
  if (wasOtaActive_) {
    wasOtaActive_ = false;
    firstFrame_ = true;
  }

  // 3. Man hinh kiem tra trang thai khi nhan giu nut BOOT
  if (systemStatus.visible) {
    if (firstFrame_ || systemStatus != previousSystemStatus_) {
      renderStatusOverlay(systemStatus, settings);
      previousSystemStatus_ = systemStatus;
      firstFrame_ = false;
    }
    return;
  }
  if (previousSystemStatus_.visible) firstFrame_ = true;

  const int64_t clockMs = localClockMillis(state);
  const int64_t currentMinute = (clockMs == INT64_MIN) ? INT64_MIN : (clockMs / 60000LL);
  clockActive_ = (clockMs != INT64_MIN);

  const bool over = isOverspeedNow(state, settings);
  const bool blinkPhase = ((esp_timer_get_time() / 350000ULL) & 1ULL) != 0ULL;
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
  const bool borderWanted = over && settings.overspeedBorder;
#else
  const bool borderWanted = false;
#endif
  overspeedBorderActive_ = over;

  const bool navMode = isNavViewActive(state, settings);
  const bool fullRedraw = firstFrame_ || (navMode != wasNavMode_) ||
                          hasSettingsChanged(settings, previousSettings_);

  const bool minuteDirty = (currentMinute != renderedMinute_);
  const bool leftTopDirty = fullRedraw || (!navMode && minuteDirty) ||
                            (navMode && (state.maneuver != previous_.maneuver ||
                                         state.maneuverDistanceM != previous_.maneuverDistanceM ||
                                         std::strcmp(state.nextStreet.data(), previous_.nextStreet.data()) != 0 ||
                                         std::strcmp(state.currentStreet.data(), previous_.currentStreet.data()) != 0));

  bool lanesOrEtaChanged = (state.laneCount != previous_.laneCount) ||
                           (state.remainingMeters != previous_.remainingMeters) ||
                           (std::strcmp(state.eta.data(), previous_.eta.data()) != 0);
  for (uint8_t i = 0; !lanesOrEtaChanged && i < state.laneCount; ++i) {
    if (!(state.lanes[i] == previous_.lanes[i])) lanesOrEtaChanged = true;
  }
  const bool leftMidDirty = fullRedraw || (!navMode && (minuteDirty || state.connected != previous_.connected)) ||
                            (navMode && (lanesOrEtaChanged || state.maneuver != previous_.maneuver));

  const bool leftBotDirty = fullRedraw ||
                            (std::strcmp(state.currentStreet.data(), previous_.currentStreet.data()) != 0);

  const bool speedDirty = fullRedraw ||
                          (adjustedSpeed(state.speedKmh, settings) != adjustedSpeed(previous_.speedKmh, previousSettings_)) ||
                          (over != isOverspeedNow(previous_, previousSettings_)) ||
                          (over && blinkPhase != previousBlinkPhase_);

  const bool limitDirty = fullRedraw || (state.speedLimitKmh != previous_.speedLimitKmh);

  bool alertDirty = fullRedraw || !(state.nearestAlert == previous_.nearestAlert) ||
                    (state.upcomingAlertCount != previous_.upcomingAlertCount) ||
                    (state.noPassingZone != previous_.noPassingZone) ||
                    (state.noPassingRemainingM != previous_.noPassingRemainingM);
  for (uint8_t i = 0; !alertDirty && i < state.upcomingAlertCount; ++i) {
    if (!(state.upcomingAlerts[i] == previous_.upcomingAlerts[i])) alertDirty = true;
  }

  const bool rightBotDirty = fullRedraw || (state.connected != previous_.connected) ||
                             (navMode && minuteDirty);

  previous_ = state;
  previousSettings_ = settings;
  previousSystemStatus_ = systemStatus;
  renderedMinute_ = currentMinute;
  previousBlinkPhase_ = blinkPhase;
  wasNavMode_ = navMode;
  firstFrame_ = false;

  // Render Left Column
  if (leftTopDirty) {
    Canvas c(buffer_, kRegLeftTop.width, kRegLeftTop.height);
    paintLeftTop(c, kRegLeftTop, state, settings, systemStatus, clockMs, blinkPhase);
    (void)DisplayDriver::instance().drawRegion(kRegLeftTop, buffer_);
  }
  if (leftMidDirty) {
    Canvas c(buffer_, kRegLeftMid.width, kRegLeftMid.height);
    paintLeftMid(c, kRegLeftMid, state, settings, systemStatus, clockMs, blinkPhase);
    (void)DisplayDriver::instance().drawRegion(kRegLeftMid, buffer_);
  }
  if (leftBotDirty) {
    Canvas c(buffer_, kRegLeftBot.width, kRegLeftBot.height);
    paintLeftBot(c, kRegLeftBot, state, settings, systemStatus, clockMs, blinkPhase);
    (void)DisplayDriver::instance().drawRegion(kRegLeftBot, buffer_);
  }

  // Render Right Speed (PHONG TO 1.38x tu kNumberLarge!)
  if (speedDirty) {
    Canvas c(buffer_, kRegRightSpeed.width, kRegRightSpeed.height);
    c.clear(kBgBlack);
    c.fillRect(0, kRegRightSpeed.height - 1, kRegRightSpeed.width, 1, kDivider);

    char sbuf[12];
    const int dispSpd = adjustedSpeed(state.speedKmh, settings);
    std::snprintf(sbuf, sizeof(sbuf), "%d", dispSpd);
    const float scale = (dispSpd >= 100) ? 1.02f : 1.38f;
    const int yPos = (dispSpd >= 100) ? 24 : 12;
    const uint16_t spdCol = (over && blinkPhase) ? kRedSign : kWhite;

    drawScaledDigits(buffer_, kRegRightSpeed.width, kRegRightSpeed.height,
                     kRegRightSpeed.width / 2 + 2, yPos, sbuf, assets::kNumberLarge, scale, spdCol, true);
    c.fontText(0, 104, "KM/H", assets::kTextSmall, kMuted, kRegRightSpeed.width, true);
    (void)DisplayDriver::instance().drawRegion(kRegRightSpeed, buffer_);
  }

  // Render Right Speed Limit Sign (PHONG TO O74px, R = 37px!)
  if (limitDirty) {
    Canvas c(buffer_, kRegRightLimit.width, kRegRightLimit.height);
    c.clear(kBgBlack);
    c.fillRect(0, kRegRightLimit.height - 1, kRegRightLimit.width, 1, kDivider);

    constexpr float cx = 38.0f, cy = 62.0f;
    if (state.speedLimitKmh > 0) {
      drawDiscAA(buffer_, kRegRightLimit.width, kRegRightLimit.height, cx, cy, 37.0f, kRedSign);
      drawDiscAA(buffer_, kRegRightLimit.width, kRegRightLimit.height, cx, cy, 28.5f, kWhite);
      char lbuf[12];
      std::snprintf(lbuf, sizeof(lbuf), "%d", state.speedLimitKmh);
      const float lScale = (state.speedLimitKmh >= 100) ? 0.46f : 0.62f;
      const int ly = (state.speedLimitKmh >= 100) ? 49 : 44;
      drawScaledDigits(buffer_, kRegRightLimit.width, kRegRightLimit.height,
                       static_cast<int>(cx), ly, lbuf, assets::kNumberLarge, lScale, colors::Black, true);
    } else {
      drawDiscAA(buffer_, kRegRightLimit.width, kRegRightLimit.height, cx, cy, 35.0f, kTrack);
      drawDiscAA(buffer_, kRegRightLimit.width, kRegRightLimit.height, cx, cy, 28.5f, kBgBlack);
      c.fontText(0, 54, "--", assets::kTextMedium, kMuted, static_cast<int>(cx * 2), true);
    }
    (void)DisplayDriver::instance().drawRegion(kRegRightLimit, buffer_);
  }

  // Render 3 Alert Cells & Right Footer
  if (alertDirty) {
    Canvas c(buffer_, kRegRightAlert.width, kRegRightAlert.height);
    paintRightAlerts(c, kRegRightAlert, state, settings, systemStatus, clockMs, blinkPhase);
    (void)DisplayDriver::instance().drawRegion(kRegRightAlert, buffer_);
  }
  if (rightBotDirty) {
    Canvas c(buffer_, kRegRightBot.width, kRegRightBot.height);
    paintRightBot(c, kRegRightBot, state, settings, systemStatus, clockMs, blinkPhase);
    (void)DisplayDriver::instance().drawRegion(kRegRightBot, buffer_);
  }

  if (borderWanted || overspeedBorderActive_) {
    renderOverspeedBorder(borderWanted, blinkPhase);
  }
}

} // namespace waze_hud
