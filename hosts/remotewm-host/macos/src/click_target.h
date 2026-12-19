#pragma once
#import <ApplicationServices/ApplicationServices.h>
#include "window_model.h"

namespace remotewm::host::mac {
AxHit clickHit(AXUIElementRef target, pid_t pid, RectD expected, PointD point);
bool isShellOverlay(const CgWindow& window);
}  // namespace remotewm::host::mac
