// SPDX-License-Identifier: GPL-3.0-or-later
#include "launcher/ui.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <vector>

#include "assets/pc_textures.h"
#include "config/fixes.h"
#include "input/pc_controls.h"

namespace ballas::launcher {

namespace {

// ---------------------------------------------------------------------------
// Vulkan and window plumbing (after Dear ImGui's SDL3 + Vulkan example).

struct Gpu {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family = UINT32_MAX;
  VkQueue queue = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  ImGui_ImplVulkanH_Window wd;
  bool rebuild = false;
  static constexpr uint32_t kMinImages = 2;

  bool init(SDL_Window* window, std::string* error) {
    auto fail = [error](const char* what) {
      if (error) *error = what;
      return false;
    };
    Uint32 n = 0;
    const char* const* exts = SDL_Vulkan_GetInstanceExtensions(&n);
    if (!exts) return fail("no Vulkan instance extensions for the window");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ProjectBallas launcher";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = n;
    ici.ppEnabledExtensionNames = exts;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
    if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) return fail("cannot create a Vulkan surface");
    physical = ImGui_ImplVulkanH_SelectPhysicalDevice(instance);
    if (!physical) return fail("no Vulkan device");
    queue_family = ImGui_ImplVulkanH_SelectQueueFamilyIndex(physical);
    VkBool32 present = VK_FALSE;
    if (queue_family != UINT32_MAX) vkGetPhysicalDeviceSurfaceSupportKHR(physical, queue_family, surface, &present);
    if (!present) return fail("the Vulkan device cannot present to the window");

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dev_ext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = &dev_ext;
    if (vkCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) return fail("vkCreateDevice failed");
    vkGetDeviceQueue(device, queue_family, 0, &queue);

    const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    wd.Surface = surface;
    wd.SurfaceFormat =
        ImGui_ImplVulkanH_SelectSurfaceFormat(physical, surface, formats, 2, VK_COLORSPACE_SRGB_NONLINEAR_KHR);
    VkPresentModeKHR fifo = VK_PRESENT_MODE_FIFO_KHR;
    wd.PresentMode = ImGui_ImplVulkanH_SelectPresentMode(physical, surface, &fifo, 1);
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    ImGui_ImplVulkanH_CreateOrResizeWindow(instance, physical, device, &wd, queue_family, nullptr, w, h, kMinImages, 0);
    return true;
  }

  bool init_imgui() {
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_1;
    ii.Instance = instance;
    ii.PhysicalDevice = physical;
    ii.Device = device;
    ii.QueueFamily = queue_family;
    ii.Queue = queue;
    ii.DescriptorPoolSize = 16;  // the backend makes its own pool
    ii.MinImageCount = kMinImages;
    ii.ImageCount = wd.ImageCount;
    ii.PipelineInfoMain.RenderPass = wd.RenderPass;
    ii.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    return ImGui_ImplVulkan_Init(&ii);
  }

  void resize_if_needed(SDL_Window* window) {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w > 0 && h > 0 && (rebuild || wd.Width != w || wd.Height != h)) {
      ImGui_ImplVulkan_SetMinImageCount(kMinImages);
      ImGui_ImplVulkanH_CreateOrResizeWindow(instance, physical, device, &wd, queue_family, nullptr, w, h, kMinImages, 0);
      wd.FrameIndex = 0;
      rebuild = false;
    }
  }

  void render(ImDrawData* draw) {
    VkSemaphore acquired = wd.FrameSemaphores[wd.SemaphoreIndex].ImageAcquiredSemaphore;
    VkSemaphore done = wd.FrameSemaphores[wd.SemaphoreIndex].RenderCompleteSemaphore;
    VkResult r = vkAcquireNextImageKHR(device, wd.Swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &wd.FrameIndex);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) rebuild = true;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return;
    ImGui_ImplVulkanH_Frame& fd = wd.Frames[wd.FrameIndex];
    vkWaitForFences(device, 1, &fd.Fence, VK_TRUE, UINT64_MAX);
    vkResetFences(device, 1, &fd.Fence);
    vkResetCommandPool(device, fd.CommandPool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(fd.CommandBuffer, &bi);
    VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rp.renderPass = wd.RenderPass;
    rp.framebuffer = fd.Framebuffer;
    rp.renderArea.extent = {uint32_t(wd.Width), uint32_t(wd.Height)};
    rp.clearValueCount = 1;
    rp.pClearValues = &wd.ClearValue;
    vkCmdBeginRenderPass(fd.CommandBuffer, &rp, VK_SUBPASS_CONTENTS_INLINE);
    ImGui_ImplVulkan_RenderDrawData(draw, fd.CommandBuffer);
    vkCmdEndRenderPass(fd.CommandBuffer);
    vkEndCommandBuffer(fd.CommandBuffer);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &fd.CommandBuffer;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &done;
    vkQueueSubmit(queue, 1, &si, fd.Fence);

    if (rebuild) return;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &wd.Swapchain;
    pi.pImageIndices = &wd.FrameIndex;
    r = vkQueuePresentKHR(queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) rebuild = true;
    wd.SemaphoreIndex = (wd.SemaphoreIndex + 1) % wd.SemaphoreCount;
  }

  void destroy() {
    if (device) {
      vkDeviceWaitIdle(device);
      if (wd.Swapchain) ImGui_ImplVulkanH_DestroyWindow(instance, device, &wd, nullptr);
      vkDestroyDevice(device, nullptr);
    }
    if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
    if (instance) vkDestroyInstance(instance, nullptr);
    *this = {};
  }
};

// ---------------------------------------------------------------------------
// File dialog. SDL may answer on another thread.

struct DialogResult {
  std::mutex mutex;
  std::optional<std::string> path;
};

void SDLCALL on_file_chosen(void* user, const char* const* files, int) {
  auto* result = static_cast<DialogResult*>(user);
  if (!files || !files[0]) return;  // error or cancelled
  std::lock_guard lock(result->mutex);
  result->path = files[0];
}

// ---------------------------------------------------------------------------
// The window's contents.

const ImVec4 kGood{0.45f, 0.85f, 0.45f, 1.0f};
const ImVec4 kWarn{0.95f, 0.75f, 0.30f, 1.0f};
const ImVec4 kBad{0.95f, 0.40f, 0.35f, 1.0f};
const ImVec4 kDim{0.65f, 0.65f, 0.68f, 1.0f};

struct Ui {
  Model& model;
  SDL_Window* window;
  DialogResult dialog;
  DialogResult pc_dialog;  // the PC game folder
  char iso_buf[4096] = {};
  std::string status;  // last action, shown in the bottom bar
  bool status_bad = false;

  explicit Ui(Model& m, SDL_Window* w) : model(m), window(w) { sync_iso_buf(); }

  void sync_iso_buf() { std::snprintf(iso_buf, sizeof iso_buf, "%s", model.settings().iso_path.c_str()); }

  void poll_dialog() {
    std::lock_guard lock(dialog.mutex);
    if (dialog.path) {
      model.set_iso(*dialog.path);
      sync_iso_buf();
      dialog.path.reset();
    }
    std::lock_guard pc_lock(pc_dialog.mutex);
    if (pc_dialog.path) {
      model.settings().pc_game_dir = *pc_dialog.path;
      pc_dialog.path.reset();
    }
  }

  void browse_pc_game() {
    const std::string& start = model.settings().pc_game_dir;
    SDL_ShowOpenFolderDialog(on_file_chosen, &pc_dialog, window, start.empty() ? nullptr : start.c_str(), false);
  }

  void browse() {
    static const SDL_DialogFileFilter filters[] = {{"PS2 disc images (*.iso)", "iso;ISO"}, {"All files", "*"}};
    std::string start = model.settings().iso_path;
    if (!start.empty()) start = std::filesystem::path(start).parent_path().string();
    SDL_ShowOpenFileDialog(on_file_chosen, &dialog, window, filters, 2, start.empty() ? nullptr : start.c_str(), false);
  }

  bool save() {
    std::string err;
    if (!model.save(&err)) {
      status = "Could not save the settings: " + err;
      status_bad = true;
      return false;
    }
    status = "Settings saved to " + model.settings_path();
    status_bad = false;
    return true;
  }

  void game_tab() {
    ImGui::SeparatorText("Disc image");
    ImGui::TextColored(kDim, "Your own copy of the game. It is only read, never changed or copied.");
    const float browse_w = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(-browse_w - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::InputTextWithHint("##iso", "/path/to/game.iso", iso_buf, sizeof iso_buf,
                                 ImGuiInputTextFlags_EnterReturnsTrue) ||
        ImGui::IsItemDeactivatedAfterEdit())
      model.set_iso(iso_buf);
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) browse();

    const IsoCheck& iso = model.iso();
    const ImVec4 colour = iso.state == IsoCheck::State::Supported ? kGood
                          : iso.state == IsoCheck::State::Unknown ? kWarn
                          : iso.state == IsoCheck::State::Empty   ? kDim
                                                                  : kBad;
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextWrapped("%s", iso.message.c_str());
    ImGui::PopStyleColor();

    ImGui::SeparatorText("Settings file");
    ImGui::TextColored(kDim, "%s", model.settings_path().c_str());
  }

  void fixes_tab() {
    ImGui::TextColored(kDim, "Corrections ProjectBallas makes on top of the original game.");
    for (const config::FixInfo& f : config::fixes()) {
      ImGui::PushID(f.id.data(), f.id.data() + f.id.size());
      ImGui::Spacing();
      bool on = model.settings().fix(f.id);
      if (ImGui::Checkbox(std::string(f.title).c_str(), &on)) model.settings().set_fix(f.id, on);
      ImGui::SameLine();
      const ImVec4 tag = f.kind == config::FixKind::Fix ? kGood : f.kind == config::FixKind::Enhancement ? kWarn : kDim;
      ImGui::TextColored(tag, "[%s]", std::string(config::fix_kind_name(f.kind)).c_str());
      ImGui::Indent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::PushStyleColor(ImGuiCol_Text, kDim);
      ImGui::TextWrapped("%s", std::string(f.description).c_str());
      ImGui::PopStyleColor();
      ImGui::Unindent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::PopID();
    }
    ImGui::Spacing();
    if (ImGui::Button("Restore defaults")) model.reset_fixes();
  }

  void mod_row(const std::string& id, const mods::Manifest* m) {
    ImGui::PushID(id.c_str());
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    bool on = model.mod_enabled(id);
    if (ImGui::Checkbox("##on", &on)) model.set_mod_enabled(id, on);
    ImGui::TableNextColumn();
    if (m) {
      ImGui::Text("%s", m->name.c_str());
      if (!m->version.empty() || !m->author.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(kDim, "%s%s%s", m->version.c_str(), m->author.empty() ? "" : " by ", m->author.c_str());
      }
      if (!m->description.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", m->description.c_str());
    } else {
      ImGui::Text("%s", id.c_str());
    }
    ImGui::TableNextColumn();
    if (on) {
      if (ImGui::ArrowButton("##up", ImGuiDir_Up)) model.move_mod(id, -1);
      ImGui::SameLine();
      if (ImGui::ArrowButton("##down", ImGuiDir_Down)) model.move_mod(id, +1);
    }
    ImGui::TableNextColumn();
    if (on) {
      const std::string why = model.problem(id);
      ImGui::PushStyleColor(ImGuiCol_Text, why.empty() ? kGood : kBad);
      ImGui::TextWrapped("%s", why.empty() ? "loads" : why.c_str());
      ImGui::PopStyleColor();
    } else {
      ImGui::TextColored(kDim, "off");
    }
    ImGui::PopID();
  }

  void mods_tab() {
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped(
        "Community mods: one folder each, with a mod.ini. Mods lower in the list win when two change the same "
        "thing. This build checks them and decides the load order, but does not apply them yet.");
    ImGui::PopStyleColor();
    ImGui::Text("Folder: %s", model.mods_dir().c_str());
    if (ImGui::Button("Open folder")) {
      std::error_code ec;
      std::filesystem::create_directories(model.mods_dir(), ec);
      SDL_OpenURL(("file://" + model.mods_dir()).c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Rescan")) model.rescan_mods();

    const auto& scan = model.scan();
    const auto& order = model.settings().mods;
    auto find = [&](const std::string& id) -> const mods::Manifest* {
      for (const auto& m : scan.mods)
        if (m.id == id) return &m;
      return nullptr;
    };
    if (scan.mods.empty() && order.empty()) {
      ImGui::Spacing();
      ImGui::TextColored(kDim, "No mods installed.");
    } else if (ImGui::BeginTable("mods", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
      ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Mod", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupColumn("Order", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableHeadersRow();
      // Enabled mods first, in load order, then the rest by id. Copies: the
      // rows may change the order while they are drawn.
      const std::vector<std::string> enabled = order;
      for (const std::string& id : enabled) mod_row(id, find(id));
      for (const auto& m : scan.mods)
        if (!model.mod_enabled(m.id) && std::find(enabled.begin(), enabled.end(), m.id) == enabled.end())
          mod_row(m.id, &m);
      ImGui::EndTable();
    }
    if (!scan.errors.empty() && ImGui::CollapsingHeader("Folders that are not usable mods")) {
      for (const std::string& e : scan.errors) ImGui::BulletText("%s", e.c_str());
    }
  }

  void video_audio_tab() {
    config::Settings& s = model.settings();
    ImGui::SeparatorText("Video");
    const char* renderers[] = {"vulkan", "software"};
    int r = s.renderer == "software" ? 1 : 0;
    ImGui::SetNextItemWidth(200);
    if (ImGui::Combo("Renderer", &r, renderers, 2)) s.renderer = renderers[r];
    ImGui::SameLine();
    ImGui::TextColored(kDim, r == 0 ? "GPU (recommended)" : "slow reference rasterizer");
    ImGui::BeginDisabled(r != 0);
    const char* scales[] = {"1x (640x448, as on the PS2)", "2x (1280x896)", "3x (1920x1344, Full HD)",
                            "4x (2560x1792)"};
    int sc = std::clamp(s.scale, 1, 4) - 1;
    ImGui::SetNextItemWidth(200);
    if (ImGui::Combo("Resolution", &sc, scales, 4)) s.scale = sc + 1;
    ImGui::Checkbox("Anti-aliasing", &s.anti_aliasing);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "smooths edges with extra samples, up to two per screen pixel (slower)");
    ImGui::EndDisabled();
    ImGui::SetNextItemWidth(200);
    ImGui::SliderInt("Draw distance", &s.draw_distance, 100, 300, "%d%%");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "of the game's own; farther costs the GS more unless --hlr draws the world");
    ImGui::Checkbox("High-level renderer (experimental)", &s.high_level_renderer);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "draws the world natively, as --hlr; needed for the debug views in the F1 menu");
    ImGui::BeginDisabled(!s.high_level_renderer);
    // Off by default; turning it on asks for the user's PC copy of the game.
    if (ImGui::Checkbox("PC textures", &s.pc_textures) && s.pc_textures && !assets::is_pc_game_dir(s.pc_game_dir))
      browse_pc_game();
    ImGui::SameLine();
    ImGui::TextColored(kDim, "the PC release's textures, read from your own copy (needs the high-level renderer)");
    if (s.pc_textures) {
      ImGui::Indent();
      ImGui::TextUnformatted(s.pc_game_dir.empty() ? "No folder chosen" : s.pc_game_dir.c_str());
      ImGui::SameLine();
      if (ImGui::Button("Choose folder...")) browse_pc_game();
      if (!s.pc_game_dir.empty() && !assets::is_pc_game_dir(s.pc_game_dir))
        ImGui::TextColored(kBad, "This folder has no models/gta3.img: choose the folder of GTA San Andreas for PC.");
      ImGui::Unindent();
    }
    ImGui::EndDisabled();
    ImGui::SetNextItemWidth(200);
    ImGui::InputInt("Window width", &s.window_width, 64, 256);
    ImGui::SetNextItemWidth(200);
    ImGui::InputInt("Window height", &s.window_height, 48, 192);
    s.window_width = std::clamp(s.window_width, 320, 7680);
    s.window_height = std::clamp(s.window_height, 240, 4320);
    ImGui::Checkbox("Fullscreen", &s.fullscreen);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "F11 switches in game");
    {
      const char* keys[] = {"off", "fps", "compact", "full"};
      const char* names[] = {"Off", "FPS only", "Compact", "Full (with frame-time graph)"};
      int m = 0;
      for (int i = 0; i < 4; ++i)
        if (s.performance_overlay == keys[i]) m = i;
      ImGui::SetNextItemWidth(200);
      if (ImGui::Combo("Performance overlay", &m, names, 4)) s.performance_overlay = keys[m];
      ImGui::SameLine();
      ImGui::TextColored(kDim, "FPS, 1%% lows, frame time, CPU, GPU and RAM; F3 cycles it in game");
    }
    ImGui::SeparatorText("Audio");
    ImGui::Checkbox("Sound", &s.audio);
  }

  void controls_tab() {
    config::Settings& s = model.settings();
    ImGui::SeparatorText("Keyboard and mouse");
    const char* schemes[] = {"PC (as the PC version)", "PS2 (one key per pad button)"};
    int sc = s.control_scheme == "ps2" ? 1 : 0;
    ImGui::SetNextItemWidth(260);
    if (ImGui::Combo("Control scheme", &sc, schemes, 2)) s.control_scheme = sc == 1 ? "ps2" : "pc";
    ImGui::BeginDisabled(sc != 0);
    ImGui::SetNextItemWidth(260);
    ImGui::SliderInt("Mouse sensitivity", &s.mouse_sensitivity, 10, 400, "%d%%");
    ImGui::Checkbox("Invert mouse Y", &s.invert_mouse_y);
    ImGui::EndDisabled();
    ImGui::TextColored(kDim, "A gamepad always works too, with the PS2 layout.");
    if (sc != 0) {
      ImGui::TextWrapped(
          "PS2 scheme: W A S D left stick, I J K L right stick, arrows d-pad, Space cross, Left Shift square, "
          "F triangle, E circle, Q L1, R R1, Z L2, C R2, Enter start, Backspace select.");
      return;
    }
    if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
      ImGui::TableSetupColumn("When", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Keys", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Does", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableHeadersRow();
      for (const input::HelpRow& r : input::help()) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextColored(kDim, "%.*s", int(r.when.size()), r.when.data());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(r.keys.data(), r.keys.data() + r.keys.size());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(r.action.data(), r.action.data() + r.action.size());
      }
      ImGui::EndTable();
    }
  }

  // Returns the result once the user has chosen.
  std::optional<Result> frame() {
    poll_dialog();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("ProjectBallas", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.6f);
    ImGui::Text("ProjectBallas");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kDim, "GTA San Andreas (PS2), recompiled for PC");
    ImGui::Separator();

    const float bar_h = ImGui::GetFrameHeightWithSpacing() * 2.0f;
    ImGui::BeginChild("tabs", ImVec2(0, -bar_h));
    if (ImGui::BeginTabBar("sections")) {
      if (ImGui::BeginTabItem("Game")) {
        game_tab();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Fixes")) {
        fixes_tab();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Mods")) {
        mods_tab();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Video and audio")) {
        video_audio_tab();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Controls")) {
        controls_tab();
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }
    ImGui::EndChild();

    std::optional<Result> result;
    ImGui::Separator();
    ImGui::TextColored(status_bad ? kBad : kDim, "%s", status.c_str());
    const ImGuiStyle& st = ImGui::GetStyle();
    const float play_w = 140, other_w = 90;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - play_w - 2 * other_w - 2 * st.ItemSpacing.x);
    if (ImGui::Button("Quit", ImVec2(other_w, 0))) result = Result::Quit;
    ImGui::SameLine();
    if (ImGui::Button("Save", ImVec2(other_w, 0))) save();
    ImGui::SameLine();
    ImGui::BeginDisabled(!model.can_play());
    if (ImGui::Button("Play", ImVec2(play_w, 0)) && save()) result = Result::Play;
    ImGui::EndDisabled();
    if (!model.can_play() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Choose a disc image first (Game tab).");
    ImGui::End();
    return result;
  }
};

}  // namespace

Result run(Model& model, std::string* error) {
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
    if (error) *error = std::string("SDL_Init: ") + SDL_GetError();
    return Result::Failed;
  }
  const float scale = std::max(1.0f, SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
  SDL_Window* window = SDL_CreateWindow("ProjectBallas", int(900 * scale), int(640 * scale),
                                        SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN |
                                            SDL_WINDOW_HIGH_PIXEL_DENSITY);
  if (!window) {
    if (error) *error = std::string("SDL_CreateWindow: ") + SDL_GetError();
    SDL_Quit();
    return Result::Failed;
  }
  Gpu gpu;
  if (!gpu.init(window, error)) {
    gpu.destroy();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return Result::Failed;
  }
  SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
  SDL_ShowWindow(window);

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;  // no imgui.ini next to the game
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.FontSizeBase = 16.0f;
  style.WindowPadding = ImVec2(16, 14);
  style.FramePadding = ImVec2(8, 5);
  style.ItemSpacing = ImVec2(10, 8);
  style.FrameRounding = 4.0f;
  style.GrabRounding = 4.0f;
  style.TabRounding = 4.0f;
  style.ScaleAllSizes(scale);
  style.FontScaleDpi = scale;
  ImGui_ImplSDL3_InitForVulkan(window);
  gpu.init_imgui();
  gpu.wd.ClearValue.color = {{0.06f, 0.06f, 0.07f, 1.0f}};

  Ui ui(model, window);
  Result result = Result::Quit;
  for (bool done = false; !done;) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      ImGui_ImplSDL3_ProcessEvent(&e);
      if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) done = true;
    }
    if (done) break;
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
      SDL_Delay(20);
      continue;
    }
    gpu.resize_if_needed(window);
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    if (auto r = ui.frame()) {
      result = *r;
      done = true;
    }
    ImGui::Render();
    ImDrawData* draw = ImGui::GetDrawData();
    if (draw->DisplaySize.x > 0 && draw->DisplaySize.y > 0) gpu.render(draw);
  }

  vkDeviceWaitIdle(gpu.device);
  ImGui_ImplVulkan_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  gpu.destroy();
  SDL_DestroyWindow(window);
  SDL_Quit();
  return result;
}

}  // namespace ballas::launcher
