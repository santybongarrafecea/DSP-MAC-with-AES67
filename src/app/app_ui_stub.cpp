#include "app/app_ui.hpp"

namespace dspaes::app {
bool app_ui_supported() { return false; }
void show_startup(const std::string&) {}
bool ask_other_port(int, const std::string&) { return false; }
void start_app_ui(const UiHooks&) {}
void refresh_app_ui() {}
void stop_app_ui() {}
}  // namespace dspaes::app
