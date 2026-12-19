/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Enumerate known profile, level and tier controls on VIDC and standard V4L2.

#include <linux/videodev2.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <vector>

namespace openc2 {

template <typename Query>
std::vector<int32_t> ReadCodecMenu(uint32_t id, Query query, bool& complete,
                                   int32_t* defaultIndex = nullptr) {
    if (defaultIndex) *defaultIndex = -1;
    complete = true;
    const auto run = [&](unsigned long request, void* arg) {
        int rc;
        do {
            rc = query(request, arg);
        } while (rc < 0 && errno == EINTR);
        if (rc < 0 && errno != EINVAL && errno != ENOTTY) complete = false;
        return rc;
    };
    v4l2_queryctrl ctrl {};
    ctrl.id = id;
    if (run(VIDIOC_QUERYCTRL, &ctrl) != 0) return {};
    if (ctrl.minimum < 0 || ctrl.maximum < ctrl.minimum) {
        complete = false;
        return {};
    }

    // VIDC leaves type unset and puts the supported menu mask in flags.
    // On typed controls flags retain their standard V4L2 meaning.
    const bool vidc = ctrl.type == 0;
    if (!vidc && (ctrl.flags & V4L2_CTRL_FLAG_DISABLED)) return {};
    const bool integer = ctrl.type == V4L2_CTRL_TYPE_INTEGER;
    if (!vidc && !integer && ctrl.type != V4L2_CTRL_TYPE_MENU &&
        ctrl.type != V4L2_CTRL_TYPE_INTEGER_MENU) return {};

    if (defaultIndex) *defaultIndex = ctrl.default_value;
    std::vector<int32_t> values;
    // The supported indices fit in 32 bits. Only QUERYMENU confirms a
    // VIDC entry, even when QUERYCTRL reports a wider mask.
    const int32_t last = std::min<int32_t>(ctrl.maximum, 31);
    for (int32_t index = ctrl.minimum; index <= last; ++index) {
        if (integer) {
            if ((index - ctrl.minimum) % std::max(1, ctrl.step) == 0) values.push_back(index);
            continue;
        }
        v4l2_querymenu menu {};
        menu.id = id;
        menu.index = index;
        if (run(VIDIOC_QUERYMENU, &menu) == 0) {
            values.push_back(index);
        }
    }
    return values;
}

}  // namespace openc2
