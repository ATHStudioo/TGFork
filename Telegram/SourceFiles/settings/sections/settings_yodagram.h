#pragma once

#include "data/data_peer_id.h"

namespace Window {
class SessionController;
} // namespace Window

namespace Settings {
void ShowYodagramSettings(
	not_null<Window::SessionController*> controller,
	PeerId peer = {});
} // namespace Settings
