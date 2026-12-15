#include <huxerui/huxerui.h>
#include <huxerui/systemstatus.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace huxerui;
using namespace huxerui::systemstatus;

namespace {

Color WithAlpha(Color c, float alpha) noexcept {
  c.alpha = alpha;
  return c;
}

std::string_view ConnectivityLabel(NetworkConnectivity value) noexcept {
  switch (value) {
    case NetworkConnectivity::Online:
      return "Online";
    case NetworkConnectivity::LocalOnly:
      return "Local Only";
    case NetworkConnectivity::Offline:
      return "Offline";
    case NetworkConnectivity::Unknown:
      return "Unknown";
  }
  return "Unknown";
}

std::string_view TransportLabel(NetworkTransport value) noexcept {
  switch (value) {
    case NetworkTransport::Wifi:
      return "Wi-Fi";
    case NetworkTransport::Cellular:
      return "Cellular";
    case NetworkTransport::Ethernet:
      return "Ethernet";
    case NetworkTransport::Other:
      return "Other";
    case NetworkTransport::None:
      return "None";
    case NetworkTransport::Unknown:
      return "Unknown";
  }
  return "Unknown";
}

std::string_view PowerSourceLabel(PowerSource value) noexcept {
  switch (value) {
    case PowerSource::External:
      return "External Power";
    case PowerSource::Battery:
      return "Battery";
    case PowerSource::Unknown:
      return "Unknown";
  }
  return "Unknown";
}

std::string_view BatteryStatusLabel(BatteryStatus value) noexcept {
  switch (value) {
    case BatteryStatus::NoBattery:
      return "No Battery";
    case BatteryStatus::Charging:
      return "Charging";
    case BatteryStatus::Discharging:
      return "Discharging";
    case BatteryStatus::Full:
      return "Full";
    case BatteryStatus::NotCharging:
      return "Not Charging";
    case BatteryStatus::Unknown:
      return "Unknown";
  }
  return "Unknown";
}

std::string OptionalBoolLabel(const std::optional<bool>& value, std::string_view yes_text = "Yes",
                              std::string_view no_text = "No") {
  if (!value.has_value()) return "Undisclosed";
  return std::string(*value ? yes_text : no_text);
}

View StatusBadge(std::string text, Color bg, Color fg) {
  return Text(std::move(text), TextRole::Label)
      .With(FontSize(12.0F), Foreground(fg), Padding(EdgeInsets::Symmetric(10.0F, 4.0F)),
            Background(bg), CornerRadius(999.0F));
}

View MetricRow(std::string label, std::string value, const ColorScheme& colors) {
  return Row {
    Text(std::move(label), TextRole::Body).With(FontSize(14.0F), Foreground(colors.on_surface_variant)),
    Spacer().With(Grow(1.0F)),
    Text(std::move(value), TextRole::Label).With(FontSize(14.0F), Foreground(colors.on_surface)),
  }.With(CrossAlign(CrossAxisAlignment::Center));
}

View SectionCard(std::vector<View> children, const ColorScheme& colors) {
  return Column(std::move(children))
      .With(CrossAlign(CrossAxisAlignment::Stretch), Padding(16.0F), Spacing(12.0F),
            Background(colors.surface), CornerRadius(16.0F),
            Border(WithAlpha(colors.outline, 0.18F), 1.0F));
}

View CapabilityPill(std::string label, bool supported, const ColorScheme& colors, bool dark) {
  const Color bg = supported
      ? (dark ? Color::Rgb(24, 58, 42) : Color::Rgb(226, 246, 235))
      : WithAlpha(colors.surface_container_highest, dark ? 0.9F : 1.0F);
  const Color fg = supported
      ? (dark ? Color::Rgb(126, 231, 165) : Color::Rgb(17, 108, 56))
      : colors.on_surface_variant;
  return StatusBadge(std::move(label), bg, fg);
}

struct PreviewModel {
  State<std::optional<SystemStatusCapabilities>> capabilities{std::nullopt};
  State<std::optional<NetworkStatus>> network{std::nullopt};
  State<std::string> network_error{""};
  State<std::optional<PowerStatus>> power{std::nullopt};
  State<std::string> power_error{""};
  State<int> system_guard_count{0};
  State<int> display_guard_count{0};
  State<bool> system_busy{false};
  State<bool> display_busy{false};
  State<std::string> feedback{""};
  State<bool> feedback_is_error{false};

  Subscription network_sub;
  Subscription power_sub;
  std::vector<KeepAwakeGuard> system_guards;
  std::vector<KeepAwakeGuard> display_guards;

  void ReleaseAll() {
    network_sub.Stop();
    power_sub.Stop();
    system_guards.clear();
    display_guards.clear();
    system_guard_count = 0;
    display_guard_count = 0;
  }
};

[[huxerui::composable]]
View Dashboard() {
  const auto status = UseService<SystemStatus>();
  const auto tasks = UseApplicationTaskScope();
  const auto theme = UseTheme();
  const auto& colors = theme.colors;
  const bool dark = theme.brightness == ThemeBrightness::Dark;
  const auto model_slot = UseState(std::shared_ptr<PreviewModel>{});

  auto refresh_all = [status, tasks](const std::shared_ptr<PreviewModel>& model) {
    const auto caps = status->GetCapabilities();
    if (caps.Succeeded()) {
      model->capabilities = caps.Value();
    }
    tasks.Launch([status, model]() -> Task<void> {
      const auto net = co_await status->QueryNetworkStatusAsync();
      if (net.Succeeded()) {
        model->network = net.Value();
        model->network_error = std::string{};
      } else {
        model->network_error = net.Error().message;
      }

      const auto pwr = co_await status->QueryPowerStatusAsync();
      if (pwr.Succeeded()) {
        model->power = pwr.Value();
        model->power_error = std::string{};
      } else {
        model->power_error = pwr.Error().message;
      }
      model->feedback = "Snapshot refreshed.";
      model->feedback_is_error = false;
    });
  };

  Lifecycle([status, model_slot]() {
    auto model = std::make_shared<PreviewModel>();
    const auto caps = status->GetCapabilities();
    if (caps.Succeeded()) {
      model->capabilities = caps.Value();
    }

    auto net_res = status->SubscribeNetwork([model](StatusResult<NetworkStatus> update) {
      if (update.Succeeded()) {
        model->network = update.Value();
        model->network_error = std::string{};
      } else {
        model->network_error = update.Error().message;
      }
    });
    if (net_res.Succeeded()) {
      model->network_sub = std::move(net_res).Value();
    } else {
      model->network_error = net_res.Error().message;
    }

    auto pwr_res = status->SubscribePower([model](StatusResult<PowerStatus> update) {
      if (update.Succeeded()) {
        model->power = update.Value();
        model->power_error = std::string{};
      } else {
        model->power_error = update.Error().message;
      }
    });
    if (pwr_res.Succeeded()) {
      model->power_sub = std::move(pwr_res).Value();
    } else {
      model->power_error = pwr_res.Error().message;
    }

    model_slot = model;
    return [model] { model->ReleaseAll(); };
  });

  const std::shared_ptr<PreviewModel> model = model_slot;
  if (!model) {
    return Column {
      TopAppBar("SystemStatus"),
      Column {
        Text("Loading SystemStatus...", TextRole::Body).With(Foreground(colors.on_surface_variant)),
      }.With(Padding(24.0F)),
    }.With(CrossAlign(CrossAxisAlignment::Stretch), Background(colors.background));
  }

  const std::optional<SystemStatusCapabilities> caps = model->capabilities;
  const std::optional<NetworkStatus> net = model->network;
  const std::string net_err = model->network_error;
  const std::optional<PowerStatus> pwr = model->power;
  const std::string pwr_err = model->power_error;
  const int sys_count = model->system_guard_count;
  const int disp_count = model->display_guard_count;
  const bool sys_busy = model->system_busy;
  const bool disp_busy = model->display_busy;
  const std::string feedback = model->feedback;
  const bool feedback_is_error = model->feedback_is_error;

  const Color ok_bg = dark ? Color::Rgb(24, 58, 42) : Color::Rgb(226, 246, 235);
  const Color ok_fg = dark ? Color::Rgb(126, 231, 165) : Color::Rgb(17, 108, 56);
  const Color warn_bg = dark ? Color::Rgb(68, 51, 18) : Color::Rgb(255, 244, 214);
  const Color warn_fg = dark ? Color::Rgb(255, 212, 112) : Color::Rgb(148, 92, 0);
  const Color err_bg = dark ? Color::Rgb(74, 28, 32) : Color::Rgb(253, 232, 234);
  const Color err_fg = dark ? Color::Rgb(255, 148, 156) : Color::Rgb(180, 35, 44);
  const Color info_bg = colors.primary_container;
  const Color info_fg = colors.on_primary_container;
  const Color neutral_bg = colors.surface_container_highest;
  const Color neutral_fg = colors.on_surface_variant;

  std::string net_badge_text = "Checking";
  Color net_badge_bg = neutral_bg;
  Color net_badge_fg = neutral_fg;
  if (!net_err.empty()) {
    net_badge_text = "Unavailable";
    net_badge_bg = err_bg;
    net_badge_fg = err_fg;
  } else if (net.has_value()) {
    net_badge_text = std::string(ConnectivityLabel(net->connectivity));
    if (net->connectivity == NetworkConnectivity::Online) {
      net_badge_bg = ok_bg;
      net_badge_fg = ok_fg;
    } else if (net->connectivity == NetworkConnectivity::LocalOnly) {
      net_badge_bg = warn_bg;
      net_badge_fg = warn_fg;
    } else if (net->connectivity == NetworkConnectivity::Offline) {
      net_badge_bg = err_bg;
      net_badge_fg = err_fg;
    }
  }

  std::vector<View> net_rows;
  net_rows.push_back(Row {
    Text("Network", TextRole::Title).With(FontSize(17.0F), Foreground(colors.on_surface)),
    Spacer().With(Grow(1.0F)),
    StatusBadge(net_badge_text, net_badge_bg, net_badge_fg),
  }.With(CrossAlign(CrossAxisAlignment::Center)));
  if (!net_err.empty()) {
    net_rows.push_back(Text(net_err, TextRole::Body).With(FontSize(13.0F), Foreground(err_fg)));
  } else if (net.has_value()) {
    net_rows.push_back(Divider());
    net_rows.push_back(MetricRow("Transport", std::string(TransportLabel(net->transport)), colors));
    net_rows.push_back(MetricRow("VPN Tunnel", OptionalBoolLabel(net->is_vpn, "Active", "Off"), colors));
    net_rows.push_back(MetricRow("Metered Link", OptionalBoolLabel(net->is_metered), colors));
    net_rows.push_back(MetricRow("Low Data Mode", OptionalBoolLabel(net->is_constrained), colors));
  } else {
    net_rows.push_back(Text("Waiting for network snapshot...", TextRole::Body)
                           .With(FontSize(13.0F), Foreground(colors.on_surface_variant)));
  }

  std::string pwr_badge_text = "Checking";
  Color pwr_badge_bg = neutral_bg;
  Color pwr_badge_fg = neutral_fg;
  if (!pwr_err.empty()) {
    pwr_badge_text = "Unavailable";
    pwr_badge_bg = err_bg;
    pwr_badge_fg = err_fg;
  } else if (pwr.has_value()) {
    pwr_badge_text = std::string(BatteryStatusLabel(pwr->battery_status));
    if (pwr->battery_status == BatteryStatus::Charging || pwr->battery_status == BatteryStatus::Full) {
      pwr_badge_bg = ok_bg;
      pwr_badge_fg = ok_fg;
    } else if (pwr->battery_status == BatteryStatus::Discharging &&
               pwr->battery_percent.value_or(100) <= 20) {
      pwr_badge_bg = warn_bg;
      pwr_badge_fg = warn_fg;
    } else if (pwr->battery_status == BatteryStatus::NoBattery) {
      pwr_badge_bg = info_bg;
      pwr_badge_fg = info_fg;
    }
  }

  std::vector<View> pwr_rows;
  pwr_rows.push_back(Row {
    Text("Power & Battery", TextRole::Title).With(FontSize(17.0F), Foreground(colors.on_surface)),
    Spacer().With(Grow(1.0F)),
    StatusBadge(pwr_badge_text, pwr_badge_bg, pwr_badge_fg),
  }.With(CrossAlign(CrossAxisAlignment::Center)));
  if (!pwr_err.empty()) {
    pwr_rows.push_back(Text(pwr_err, TextRole::Body).With(FontSize(13.0F), Foreground(err_fg)));
  } else if (pwr.has_value()) {
    if (pwr->battery_percent.has_value()) {
      const int pct = *pwr->battery_percent;
      pwr_rows.push_back(Row {
        Text(std::to_string(pct) + "%", TextRole::Title)
            .With(FontSize(28.0F), Foreground(colors.on_surface)),
        Spacer().With(Grow(1.0F)),
        Text(std::string(PowerSourceLabel(pwr->source)), TextRole::Label)
            .With(FontSize(13.0F), Foreground(colors.on_surface_variant)),
      }.With(CrossAlign(CrossAxisAlignment::End)));
      pwr_rows.push_back(ProgressBar(static_cast<float>(pct) / 100.0F).With(Frame{.height = 6.0F}));
    }
    pwr_rows.push_back(Divider());
    pwr_rows.push_back(MetricRow("Power Source", std::string(PowerSourceLabel(pwr->source)), colors));
    pwr_rows.push_back(MetricRow("Power Saver", OptionalBoolLabel(pwr->is_power_saver, "Enabled", "Off"), colors));
  } else {
    pwr_rows.push_back(Text("Waiting for power snapshot...", TextRole::Body)
                           .With(FontSize(13.0F), Foreground(colors.on_surface_variant)));
  }

  auto acquire_guard = [status, tasks, model](KeepAwakeMode mode) {
    if (mode == KeepAwakeMode::System) {
      model->system_busy = true;
    } else {
      model->display_busy = true;
    }
    tasks.Launch([status, model, mode]() -> Task<void> {
      const char* reason = mode == KeepAwakeMode::System
          ? "SystemStatus preview: prevent idle sleep"
          : "SystemStatus preview: keep display on";
      auto res = co_await status->AcquireKeepAwakeAsync(mode, {.reason = reason});
      if (mode == KeepAwakeMode::System) {
        model->system_busy = false;
      } else {
        model->display_busy = false;
      }
      if (!res.Succeeded()) {
        model->feedback = res.Error().message;
        model->feedback_is_error = true;
        co_return;
      }
      if (mode == KeepAwakeMode::System) {
        model->system_guards.push_back(std::move(res).Value());
        model->system_guard_count = static_cast<int>(model->system_guards.size());
        model->feedback = "System KeepAwake acquired (active guards: " +
                          std::to_string(model->system_guards.size()) + ").";
      } else {
        model->display_guards.push_back(std::move(res).Value());
        model->display_guard_count = static_cast<int>(model->display_guards.size());
        model->feedback = "Display KeepAwake acquired (active guards: " +
                          std::to_string(model->display_guards.size()) + ").";
      }
      model->feedback_is_error = false;
    });
  };

  auto release_all_mode = [model](KeepAwakeMode mode) {
    if (mode == KeepAwakeMode::System) {
      model->system_guards.clear();
      model->system_guard_count = 0;
      model->feedback = "System KeepAwake released.";
    } else {
      model->display_guards.clear();
      model->display_guard_count = 0;
      model->feedback = "Display KeepAwake released.";
    }
    model->feedback_is_error = false;
  };

  auto release_one_mode = [model](KeepAwakeMode mode) {
    if (mode == KeepAwakeMode::System && !model->system_guards.empty()) {
      model->system_guards.pop_back();
      model->system_guard_count = static_cast<int>(model->system_guards.size());
      model->feedback = "Released 1 System guard (remaining: " +
                        std::to_string(model->system_guards.size()) + ").";
      model->feedback_is_error = false;
    } else if (mode == KeepAwakeMode::Display && !model->display_guards.empty()) {
      model->display_guards.pop_back();
      model->display_guard_count = static_cast<int>(model->display_guards.size());
      model->feedback = "Released 1 Display guard (remaining: " +
                        std::to_string(model->display_guards.size()) + ").";
      model->feedback_is_error = false;
    }
  };

  std::string awake_badge_text = "Inactive";
  Color awake_badge_bg = neutral_bg;
  Color awake_badge_fg = neutral_fg;
  if (disp_count > 0) {
    awake_badge_text = "Display Active";
    awake_badge_bg = info_bg;
    awake_badge_fg = info_fg;
  } else if (sys_count > 0) {
    awake_badge_text = "System Active";
    awake_badge_bg = ok_bg;
    awake_badge_fg = ok_fg;
  }

  std::vector<View> awake_rows;
  awake_rows.push_back(Row {
    Text("KeepAwake", TextRole::Title).With(FontSize(17.0F), Foreground(colors.on_surface)),
    Spacer().With(Grow(1.0F)),
    StatusBadge(awake_badge_text, awake_badge_bg, awake_badge_fg),
  }.With(CrossAlign(CrossAxisAlignment::Center)));
  awake_rows.push_back(Divider());
  awake_rows.push_back(Row {
    Column {
      Text("Prevent System Sleep", TextRole::Label).With(FontSize(15.0F), Foreground(colors.on_surface)),
      Text("Keep CPU active while screen may turn off · Guards: " + std::to_string(sys_count), TextRole::Body)
          .With(FontSize(12.0F), Foreground(colors.on_surface_variant)),
    }.With(Grow(1.0F), Spacing(2.0F)),
    Switch(sys_count > 0)
        .OnChanged([acquire_guard, release_all_mode, sys_busy](bool checked) {
          if (sys_busy) return;
          if (checked) {
            acquire_guard(KeepAwakeMode::System);
          } else {
            release_all_mode(KeepAwakeMode::System);
          }
        })
        .With(Enabled{!sys_busy}),
  }.With(CrossAlign(CrossAxisAlignment::Center), Spacing(12.0F)));

  awake_rows.push_back(Row {
    Column {
      Text("Keep Display Awake", TextRole::Label).With(FontSize(15.0F), Foreground(colors.on_surface)),
      Text("Prevent screen dimming & idle sleep · Guards: " + std::to_string(disp_count), TextRole::Body)
          .With(FontSize(12.0F), Foreground(colors.on_surface_variant)),
    }.With(Grow(1.0F), Spacing(2.0F)),
    Switch(disp_count > 0)
        .OnChanged([acquire_guard, release_all_mode, disp_busy](bool checked) {
          if (disp_busy) return;
          if (checked) {
            acquire_guard(KeepAwakeMode::Display);
          } else {
            release_all_mode(KeepAwakeMode::Display);
          }
        })
        .With(Enabled{!disp_busy}),
  }.With(CrossAlign(CrossAxisAlignment::Center), Spacing(12.0F)));

  awake_rows.push_back(Divider());
  awake_rows.push_back(Flow {
    Button("+1 System Guard")
        .OnClick([acquire_guard] { acquire_guard(KeepAwakeMode::System); })
        .With(Enabled{!sys_busy}),
    Button("-1 System")
        .OnClick([release_one_mode] { release_one_mode(KeepAwakeMode::System); })
        .With(Enabled{sys_count > 0}),
    Button("+1 Display Guard")
        .OnClick([acquire_guard] { acquire_guard(KeepAwakeMode::Display); })
        .With(Enabled{!disp_busy}),
    Button("-1 Display")
        .OnClick([release_one_mode] { release_one_mode(KeepAwakeMode::Display); })
        .With(Enabled{disp_count > 0}),
  }.With(Spacing(8.0F)));

  if (!feedback.empty()) {
    awake_rows.push_back(Text(feedback, TextRole::Body)
                             .With(FontSize(12.0F),
                                   Foreground(feedback_is_error ? err_fg : colors.on_surface_variant),
                                   Padding(EdgeInsets::Symmetric(10.0F, 8.0F)),
                                   Background(feedback_is_error ? err_bg : neutral_bg),
                                   CornerRadius(10.0F)));
  }

  std::vector<View> cap_rows;
  cap_rows.push_back(Row {
    Text("Platform Capabilities", TextRole::Title).With(FontSize(17.0F), Foreground(colors.on_surface)),
    Spacer().With(Grow(1.0F)),
    Button("Refresh").OnClick([model, refresh_all] { refresh_all(model); }),
  }.With(CrossAlign(CrossAxisAlignment::Center)));
  if (caps.has_value()) {
    cap_rows.push_back(Flow {
      CapabilityPill("Net Query", caps->network.can_query, colors, dark),
      CapabilityPill("Net Subscribe", caps->network.can_subscribe, colors, dark),
      CapabilityPill("Transport", caps->network.reports_transport, colors, dark),
      CapabilityPill("Metered", caps->network.reports_metered, colors, dark),
      CapabilityPill("Low Data", caps->network.reports_constrained, colors, dark),
      CapabilityPill("Power Query", caps->power.can_query, colors, dark),
      CapabilityPill("Power Subscribe", caps->power.can_subscribe, colors, dark),
      CapabilityPill("Battery %", caps->power.reports_battery_percent, colors, dark),
      CapabilityPill("Power Saver", caps->power.reports_power_saver, colors, dark),
      CapabilityPill("Keep System", caps->keep_awake.supports_system, colors, dark),
      CapabilityPill("Keep Display", caps->keep_awake.supports_display, colors, dark),
      CapabilityPill("Foreground Only", caps->keep_awake.requires_foreground, colors, dark),
    }.With(Spacing(8.0F)));
  }

  return Column {
    TopAppBar("SystemStatus"),
    ScrollView(Column {
      SectionCard(std::move(net_rows), colors),
      SectionCard(std::move(pwr_rows), colors),
      SectionCard(std::move(awake_rows), colors),
      SectionCard(std::move(cap_rows), colors),
    }.With(CrossAlign(CrossAxisAlignment::Stretch), Padding(16.0F), Spacing(14.0F)))
        .With(Grow(1.0F)),
  }.With(CrossAlign(CrossAxisAlignment::Stretch), Background(colors.background));
}

} // namespace

View App() {
  if (UseSystemThemeBrightness() == ThemeBrightness::Dark) {
    return MaterialDarkTheme {Dashboard()};
  }
  return MaterialTheme {Dashboard()};
}

const Application application{
    App,
    {
        .window = {
            .title = "SystemStatus Preview",
            .initial_size = {480.0F, 760.0F},
        },
        .application_hooks = {huxerui::systemstatus::Install},
    },
};
