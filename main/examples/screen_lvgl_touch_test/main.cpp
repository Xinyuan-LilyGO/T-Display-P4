#include "lilygo_device_driver.h"
#include "lvgl.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace board = lilygo_device_driver::t_display_p4;
using DeviceDriver = lilygo_device_driver::TDisplayP4Driver;

namespace {
constexpr size_t kTouchDisplayPointCount = 10;
constexpr size_t kTouchTraceMaxPointCount = 100;
constexpr int kTouchTraceLineWidth = 6;
constexpr int kTouchMarkerSize = 42;
constexpr uint32_t kTickPeriodMs = 1;
constexpr std::array<uint32_t, 7> kBackgrounds = {
    0xE8E8E8, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF, 0x000000, 0x000000};
constexpr std::array<const char*, 7> kModeNames = {
    "Default", "Red", "Green", "Blue", "White", "Black", "Border"};

cpp_bus_driver::TouchFrame g_frame;
lv_point_t g_raw_primary;
std::array<lv_point_precise_t, kTouchTraceMaxPointCount> g_trace;
size_t g_trace_count = 0;
std::array<lv_obj_t*, kTouchDisplayPointCount> g_markers;
lv_obj_t* g_page;
lv_obj_t* g_data_label;
lv_obj_t* g_trace_line;
lv_obj_t* g_border_pattern;
lv_obj_t* g_mode_button;
lv_obj_t* g_mode_label;
size_t g_mode = 0;
uint8_t* g_rotation_buffer = nullptr;
bool g_dpi_callback_ready = false;

lv_color_format_t ScreenColorFormat() {
  return DeviceDriver::GetInstance().screen_info().bits_per_pixel == 24
             ? LV_COLOR_FORMAT_RGB888
             : LV_COLOR_FORMAT_RGB565;
}

void RefreshTouchData() {
  static char last_text[768] = {};
  char text[768];
  int used = std::snprintf(text, sizeof(text),
      "touch data:\nactive: %u/%u\ntrace: %u\n",
      static_cast<unsigned>(g_frame.contact_count),
      static_cast<unsigned>(kTouchDisplayPointCount),
      static_cast<unsigned>(g_trace_count));
  const int width = lv_display_get_horizontal_resolution(nullptr);
  const int height = lv_display_get_vertical_resolution(nullptr);
  for (size_t index = 0; index < kTouchDisplayPointCount; ++index) {
    if (index < g_frame.contact_count) {
      const auto& contact = g_frame.contacts[index];
      used += std::snprintf(text + used, sizeof(text) - used,
          "P%02u id:%02u x:%4d y:%4d p:%3u\n",
          static_cast<unsigned>(index + 1), static_cast<unsigned>(contact.id),
          static_cast<int>(contact.x), static_cast<int>(contact.y),
          static_cast<unsigned>(contact.pressure));
      lv_obj_set_pos(g_markers[index],
          std::clamp<int>(contact.x - kTouchMarkerSize / 2, 0,
              std::max(0, width - kTouchMarkerSize)),
          std::clamp<int>(contact.y - kTouchMarkerSize / 2, 0,
              std::max(0, height - kTouchMarkerSize)));
      lv_obj_remove_flag(g_markers[index], LV_OBJ_FLAG_HIDDEN);
    } else {
      used += std::snprintf(text + used, sizeof(text) - used,
          "P%02u id:-- x:---- y:---- p:---\n",
          static_cast<unsigned>(index + 1));
      lv_obj_add_flag(g_markers[index], LV_OBJ_FLAG_HIDDEN);
    }
  }
  if (std::strcmp(last_text, text) != 0) {
    std::memcpy(last_text, text, std::strlen(text) + 1);
    lv_label_set_text(g_data_label, text);
  }
}

void ReadTouch(lv_indev_t*, lv_indev_data_t* data) {
  auto& driver = DeviceDriver::GetInstance();
  cpp_bus_driver::TouchFrame frame;
  cpp_bus_driver::TouchReadStatus status = cpp_bus_driver::TouchReadStatus::kNoData;
  if (driver.screen_type() == board::device::ScreenType::kHi8561 &&
      driver.chip().hi8561_touch != nullptr) {
    status = driver.chip().hi8561_touch->ReadTouchFrame(&frame);
  } else if (driver.screen_type() == board::device::ScreenType::kRm69a10 &&
             driver.chip().gt9895 != nullptr) {
    status = driver.chip().gt9895->ReadTouchFrame(&frame);
  }

  if (status == cpp_bus_driver::TouchReadStatus::kBusError ||
      status == cpp_bus_driver::TouchReadStatus::kInvalidData) {
    frame = cpp_bus_driver::TouchFrame();
  }
  if (status == cpp_bus_driver::TouchReadStatus::kSuccess ||
      driver.screen_type() != board::device::ScreenType::kRm69a10 ||
      frame.event_flags != 0 ||
      status != cpp_bus_driver::TouchReadStatus::kNoData) {
    g_frame = frame;
    if (g_frame.contact_count) {
      g_raw_primary.x = g_frame.contacts[0].x;
      g_raw_primary.y = g_frame.contacts[0].y;
    }
    for (size_t index = 0; index < g_frame.contact_count; ++index) {
      auto& contact = g_frame.contacts[index];
      lv_point_t point = {contact.x, contact.y};
      lv_display_rotate_point(lv_display_get_default(), &point);
      contact.x = point.x;
      contact.y = point.y;
    }
  }
  data->state = g_frame.contact_count ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
  if (g_frame.contact_count) {
    data->point = g_raw_primary;
  }
  RefreshTouchData();
}

void TraceEvent(lv_event_t* event) {
  const auto code = lv_event_get_code(event);
  if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) return;
  lv_indev_t* indev = lv_indev_get_act();
  if (indev == nullptr) return;
  lv_point_t point;
  lv_indev_get_point(indev, &point);
  if (code == LV_EVENT_PRESSED) g_trace_count = 0;
  if (g_trace_count && g_trace[g_trace_count - 1].x == point.x &&
      g_trace[g_trace_count - 1].y == point.y) return;
  if (g_trace_count == g_trace.size()) {
    std::memmove(g_trace.data(), g_trace.data() + 1,
        (g_trace.size() - 1) * sizeof(g_trace[0]));
    --g_trace_count;
  }
  g_trace[g_trace_count].x = point.x;
  g_trace[g_trace_count].y = point.y;
  ++g_trace_count;
  lv_line_set_points(g_trace_line, g_trace.data(), g_trace_count);
  lv_obj_remove_flag(g_trace_line, LV_OBJ_FLAG_HIDDEN);
  RefreshTouchData();
}

void SetMode() {
  const bool dark_text = g_mode == 0 || g_mode == 2 || g_mode == 4;
  const lv_color_t foreground = lv_color_hex(dark_text ? 0x000000 : 0xFFFFFF);
  lv_obj_set_style_bg_color(g_page, lv_color_hex(kBackgrounds[g_mode]), 0);
  lv_obj_set_style_text_color(g_data_label, foreground, 0);
  lv_obj_set_style_text_color(g_mode_label, foreground, 0);
  lv_obj_set_style_border_color(g_mode_button, foreground, 0);
  lv_label_set_text_fmt(g_mode_label, "Mode: %s", kModeNames[g_mode]);
  lv_obj_center(g_mode_label);
  if (g_mode == 6) lv_obj_remove_flag(g_border_pattern, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(g_border_pattern, LV_OBJ_FLAG_HIDDEN);
}

void AddPatternRect(lv_obj_t* parent, int x, int y, int width, int height,
    uint32_t color) {
  lv_obj_t* rect = lv_obj_create(parent);
  lv_obj_remove_style_all(rect);
  lv_obj_remove_flag(rect, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(rect, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(rect, x, y);
  lv_obj_set_size(rect, width, height);
  lv_obj_set_style_bg_color(rect, lv_color_hex(color), 0);
  lv_obj_set_style_bg_opa(rect, LV_OPA_COVER, 0);
}

void AddPatternFrame(lv_obj_t* parent, int inset, int thickness, int total_w,
    int total_h, uint32_t color) {
  const int width = total_w - 2 * inset;
  const int height = total_h - 2 * inset;
  AddPatternRect(parent, inset, inset, width, thickness, color);
  AddPatternRect(parent, inset, total_h - inset - thickness, width, thickness, color);
  AddPatternRect(parent, inset, inset, thickness, height, color);
  AddPatternRect(parent, total_w - inset - thickness, inset, thickness, height, color);
}

void CreateUi() {
  const int width = lv_display_get_horizontal_resolution(nullptr);
  const int height = lv_display_get_vertical_resolution(nullptr);
  g_page = lv_screen_active();
  lv_obj_remove_style_all(g_page);
  lv_obj_set_style_bg_opa(g_page, LV_OPA_COVER, 0);
  lv_obj_remove_flag(g_page, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(g_page, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_page, TraceEvent, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(g_page, TraceEvent, LV_EVENT_PRESSING, nullptr);

  g_border_pattern = lv_obj_create(g_page);
  lv_obj_remove_style_all(g_border_pattern);
  lv_obj_remove_flag(g_border_pattern, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(g_border_pattern, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(g_border_pattern, 0, 0);
  lv_obj_set_size(g_border_pattern, width, height);
  AddPatternFrame(g_border_pattern, 0, 2, width, height, 0xFFFFFF);
  AddPatternFrame(g_border_pattern, 8, 2, width, height, 0x00FF00);
  AddPatternFrame(g_border_pattern, 16, 2, width, height, 0x00FFFF);
  for (int x : {0, width - 32}) {
    for (int y : {0, height - 32}) {
      AddPatternRect(g_border_pattern, x, y, 32, 3, 0x00FF00);
      AddPatternRect(g_border_pattern, x, y + 29, 32, 3, 0x00FF00);
      AddPatternRect(g_border_pattern, x, y, 3, 32, 0x00FF00);
      AddPatternRect(g_border_pattern, x + 29, y, 3, 32, 0x00FF00);
    }
  }
  AddPatternRect(g_border_pattern, width / 4, height / 4, width / 2, 1, 0xFFFFFF);
  AddPatternRect(g_border_pattern, width / 4, 3 * height / 4, width / 2, 1, 0xFFFFFF);
  AddPatternRect(g_border_pattern, width / 4, height / 4, 1, height / 2, 0xFFFFFF);
  AddPatternRect(g_border_pattern, 3 * width / 4 - 1, height / 4, 1, height / 2 + 1, 0xFFFFFF);
  AddPatternRect(g_border_pattern, width / 2 - 20, height / 2, 41, 1, 0xFFFFFF);
  AddPatternRect(g_border_pattern, width / 2, height / 2 - 20, 1, 41, 0xFFFFFF);

  g_data_label = lv_label_create(g_page);
  lv_obj_set_pos(g_data_label, 20, 70);
  lv_obj_remove_flag(g_data_label, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t* surface = lv_obj_create(g_page);
  lv_obj_remove_style_all(surface);
  lv_obj_remove_flag(surface, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(surface, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(surface, LV_OBJ_FLAG_FLOATING);
  lv_obj_set_pos(surface, 0, 0);
  lv_obj_set_size(surface, width, height);
  g_trace_line = lv_line_create(surface);
  lv_obj_remove_flag(g_trace_line, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(g_trace_line, LV_OBJ_FLAG_HIDDEN);
  lv_obj_set_style_line_color(g_trace_line, lv_color_hex(0xFF3B30), 0);
  lv_obj_set_style_line_width(g_trace_line, kTouchTraceLineWidth, 0);
  lv_obj_set_style_line_rounded(g_trace_line, true, 0);
  for (size_t index = 0; index < g_markers.size(); ++index) {
    lv_obj_t* marker = lv_obj_create(surface);
    g_markers[index] = marker;
    lv_obj_remove_flag(marker, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(marker, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(marker, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(marker, kTouchMarkerSize, kTouchMarkerSize);
    lv_obj_set_style_radius(marker, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(marker, lv_color_hex(0x1769AA), 0);
    lv_obj_set_style_bg_opa(marker, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(marker, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(marker, 2, 0);
    lv_obj_set_style_pad_all(marker, 0, 0);
    lv_obj_t* label = lv_label_create(marker);
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text_fmt(label, "%u", static_cast<unsigned>(index + 1));
    lv_obj_center(label);
  }

  g_mode_button = lv_button_create(g_page);
  lv_obj_remove_style_all(g_mode_button);
  lv_obj_set_size(g_mode_button, 110, 40);
  lv_obj_align(g_mode_button, LV_ALIGN_TOP_RIGHT, -20, 70);
  lv_obj_set_style_border_width(g_mode_button, 2, 0);
  lv_obj_set_style_radius(g_mode_button, 4, 0);
  lv_obj_add_event_cb(g_mode_button, [](lv_event_t*) {
    g_mode = (g_mode + 1) % kModeNames.size();
    SetMode();
  }, LV_EVENT_CLICKED, nullptr);
  g_mode_label = lv_label_create(g_mode_button);
  SetMode();
  RefreshTouchData();
}

void InitLvgl() {
  lv_init();
  const auto& screen = DeviceDriver::GetInstance().screen_info();
  lv_display_t* display = lv_display_create(screen.width, screen.height);
  assert(display != nullptr);
  lv_display_set_color_format(display, ScreenColorFormat());
  const size_t buffer_size = std::max(
      static_cast<size_t>(lv_draw_buf_width_to_stride(screen.width, ScreenColorFormat())) * screen.height,
      static_cast<size_t>(lv_draw_buf_width_to_stride(screen.height, ScreenColorFormat())) * screen.width);
  void* buffer = heap_caps_malloc(buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
  assert(buffer != nullptr);
  if (board::device::screen::kRotationDirection != 0) {
    g_rotation_buffer = static_cast<uint8_t*>(heap_caps_malloc(
        buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA));
    assert(g_rotation_buffer != nullptr);
  }
  lv_display_set_buffers(display, buffer, nullptr, buffer_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_flush_cb(display, [](lv_display_t* disp, const lv_area_t* area, uint8_t* pixels) {
    lv_area_t rotated_area;
    const auto rotation = lv_display_get_rotation(disp);
    if (rotation != LV_DISPLAY_ROTATION_0) {
      const auto format = lv_display_get_color_format(disp);
      rotated_area = *area;
      lv_display_rotate_area(disp, &rotated_area);
      lv_draw_sw_rotate(pixels, g_rotation_buffer, lv_area_get_width(area),
          lv_area_get_height(area), lv_draw_buf_width_to_stride(lv_area_get_width(area), format),
          lv_draw_buf_width_to_stride(lv_area_get_width(&rotated_area), format), rotation, format);
      area = &rotated_area;
      pixels = g_rotation_buffer;
    }
    auto& driver = DeviceDriver::GetInstance();
    bool sent = false;
    if (g_dpi_callback_ready && driver.screen_type() == board::device::ScreenType::kHi8561 &&
        driver.chip().hi8561 != nullptr) {
      sent = driver.chip().hi8561->SendColorStreamCoordinate(area->x1, area->y1, area->x2 + 1, area->y2 + 1, pixels);
    } else if (g_dpi_callback_ready && driver.screen_type() == board::device::ScreenType::kRm69a10 &&
               driver.chip().rm69a10 != nullptr) {
      sent = driver.chip().rm69a10->SendColorStreamCoordinate(area->x1, area->y1, area->x2 + 1, area->y2 + 1, pixels);
    }
    if (!sent) lv_display_flush_ready(disp);
  });
  esp_lcd_dpi_panel_event_callbacks_t callbacks = {
      .on_color_trans_done = [](esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void* context) -> bool {
        lv_display_flush_ready(static_cast<lv_display_t*>(context));
        return false;
      },
      .on_refresh_done = [](esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void*) -> bool { return false; },
  };
  auto& driver = DeviceDriver::GetInstance();
  if (driver.bus().screen_mipi_bus != nullptr &&
      driver.bus().screen_mipi_bus->device_handle() != nullptr) {
    g_dpi_callback_ready = esp_lcd_dpi_panel_register_event_callbacks(
        driver.bus().screen_mipi_bus->device_handle(), &callbacks, display) == ESP_OK;
    if (!g_dpi_callback_ready) {
      std::printf("Warning: DPI callback registration failed\n");
    }
  } else {
    std::printf("Warning: screen MIPI bus unavailable\n");
  }
  esp_timer_create_args_t timer_args = {};
  timer_args.callback = [](void*) { lv_tick_inc(kTickPeriodMs); };
  timer_args.name = "lvgl_tick";
  esp_timer_handle_t timer = nullptr;
  ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer));
  ESP_ERROR_CHECK(esp_timer_start_periodic(timer, kTickPeriodMs * 1000));
  switch (board::device::screen::kRotationDirection) {
    case 90: lv_display_set_rotation(display, LV_DISPLAY_ROTATION_90); break;
    case 180: lv_display_set_rotation(display, LV_DISPLAY_ROTATION_180); break;
    case 270: lv_display_set_rotation(display, LV_DISPLAY_ROTATION_270); break;
    default: lv_display_set_rotation(display, LV_DISPLAY_ROTATION_0); break;
  }
  lv_indev_t* indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, ReadTouch);
}

void LvglUiTask(void*) {
  auto& driver = DeviceDriver::GetInstance();
  InitLvgl();
  CreateUi();
  lv_refr_now(lv_display_get_default());
  if (driver.screen_type() == board::device::ScreenType::kHi8561 &&
      driver.chip().pt4103 != nullptr) {
    driver.chip().pt4103->FadeTo({.value = 1, .scale = 1}, 500, cpp_bus_driver::Pwm::FadeMode::kNoWait);
  } else if (driver.screen_type() == board::device::ScreenType::kRm69a10 &&
             driver.chip().rm69a10 != nullptr) {
    driver.chip().rm69a10->SetBrightness(255);
  }
  while (true) {
    lv_timer_handler();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
}

extern "C" void app_main() {
  auto& driver = DeviceDriver::GetInstance();
  if (!driver.InitMinimal()) std::printf("Warning: minimal initialization failed\n");
  if (!driver.InitScreen()) std::printf("Warning: screen initialization failed\n");
  if (!driver.InitTouch()) std::printf("Warning: touch initialization failed\n");
  if (!driver.InitScreenBacklight()) std::printf("Warning: backlight initialization failed\n");
  bool awake = false;
  if (driver.screen_type() == board::device::ScreenType::kHi8561 &&
      driver.chip().hi8561 != nullptr) {
    awake = driver.chip().hi8561->SetSleep(false) && driver.chip().hi8561->SetScreenOff(false);
  } else if (driver.screen_type() == board::device::ScreenType::kRm69a10 &&
             driver.chip().rm69a10 != nullptr) {
    awake = driver.chip().rm69a10->SetSleep(false) && driver.chip().rm69a10->SetScreenOff(false);
  }
  if (!awake) {
    std::printf("Warning: screen wake-up failed\n");
  }
  if (xTaskCreate(LvglUiTask, "LvglUiTask", 16 * 1024, nullptr, 2, nullptr) != pdPASS) {
    std::printf("LVGL task creation failed\n");
  }
}
