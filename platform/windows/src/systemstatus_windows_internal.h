#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <huxerui/systemstatus.h>

namespace huxerui::systemstatus::detail::win {

struct RawPowerSample {
  unsigned char ac_line_status = 255;
  unsigned char battery_flag = 255;
  unsigned char battery_life_percent = 255;
  std::optional<bool> power_saver;
};

PowerStatus ConvertPowerSample(const RawPowerSample& sample) noexcept;

NetworkConnectivity ClassifyNlmConnectivity(std::uint32_t connectivity_flags) noexcept;

std::optional<bool> ClassifyNlmCost(std::uint32_t cost_flags) noexcept;

NetworkTransport ClassifyAdapterIfType(std::uint32_t if_type) noexcept;

bool IsVpnAdapterIfType(std::uint32_t if_type) noexcept;

} // namespace huxerui::systemstatus::detail::win
