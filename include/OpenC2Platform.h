/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Identify the board and apply platform-specific codec limits.

#include <C2Component.h>
#include <cstdint>
#include <string>

namespace openc2 {

struct HardwareCaps;
enum class CodecType : uint32_t;

namespace OpenC2Platform {

// Read-only board identity shared by the codec components.
const std::string& BoardPlatform();
bool IsMsmnile();
bool IsLegacyVenusLayout();

// Apply any board-specific firmware limits to the probed codec capabilities.
void ApplyPlatformCaps(HardwareCaps& caps, C2Component::kind_t kind, CodecType type);
void LimitMsmnileCaps(HardwareCaps& caps, C2Component::kind_t kind, CodecType type);

}  // namespace OpenC2Platform
}  // namespace openc2
