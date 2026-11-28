#pragma once

#include "data/data_peer_id.h"
#include "settings/settings_type.h"

namespace Window {
class SessionController;
} // namespace Window

namespace Settings {
[[nodiscard]] Type YodagramId();
void ShowYodagramSettings(
	not_null<Window::SessionController*> controller,
	PeerId peer = {});
} // namespace Settings
