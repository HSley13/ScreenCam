#include "core/Pointer.hpp"

namespace screencam::core {

PointerPlacement placePointer(PointD mouse, RectD target, double pointerHeightPoints) {
    PointerPlacement placement;
    if (target.width <= 0.0 || target.height <= 0.0) {
        return placement;
    }
    placement.tip = PointD{(mouse.x - target.x) / target.width, (mouse.y - target.y) / target.height};
    placement.height = pointerHeightPoints / target.height;
    // Only while the mouse is over the recorded area; on another monitor, see mirrorPointer().
    placement.visible = placement.tip.x >= 0.0 && placement.tip.x < 1.0 && placement.tip.y >= 0.0 &&
                        placement.tip.y < 1.0;
    return placement;
}

PointD mirrorPointer(PointD mouse, RectD from, RectD to) {
    if (from.width <= 0.0 || from.height <= 0.0) {
        return to.center();
    }
    return PointD{to.x + (mouse.x - from.x) / from.width * to.width,
                  to.y + (mouse.y - from.y) / from.height * to.height};
}

}  // namespace screencam::core
