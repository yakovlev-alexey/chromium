// Copyright 2025 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/tabs/organizer/organizer_panel_controller.h"

#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "base/callback_list.h"
#include "base/check.h"
#include "base/functional/bind.h"
#include "base/hash/hash.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/memory/raw_ref.h"
#include "base/metrics/histogram_functions.h"
#include "base/metrics/user_metrics.h"
#include "base/metrics/user_metrics_action.h"
#include "base/numerics/clamped_math.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "chrome/app/vector_icons/vector_icons.h"
#include "chrome/browser/media/webrtc/media_capture_devices_dispatcher.h"
#include "chrome/browser/media/webrtc/media_stream_capture_indicator.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/sessions/session_restore.h"
#include "chrome/browser/sessions/session_service.h"
#include "chrome/browser/sessions/session_service_factory.h"
#include "chrome/browser/signin/identity_manager_factory.h"
#include "chrome/browser/ui/actions/actions_util.h"
#include "chrome/browser/ui/actions/chrome_action_id.h"
#include "chrome/browser/ui/animation/browser_animation_controller.h"
#include "chrome/browser/ui/animation/browser_animation_types.h"
#include "chrome/browser/ui/browser_element_identifiers.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/fullscreen/browser_window_fullscreen_controller.h"
#include "chrome/browser/ui/tabs/organizer/organizer_panel_utils.h"
#include "chrome/browser/ui/tabs/organizer/organizer_prefs.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/tabs/vertical_tab_strip_state_controller.h"
#include "chrome/browser/ui/user_education/browser_user_education_interface.h"
#include "chrome/browser/ui/views/animations/organizer_panel_animations.h"
#include "chrome/browser/ui/views/animations/tab_strip_animations.h"
#include "chrome/browser/ui/views/tabs/organizer/organizer_panel_host.h"
#include "chrome/browser/ui/views/tabs/organizer/organizer_panel_view.h"
#include "chrome/browser/ui/webui/organizer_panel/organizer_panel.mojom-shared.h"
#include "chrome/browser/ui/webui/top_chrome/top_chrome_web_ui_controller.h"
#include "chrome/browser/ui/webui/top_chrome/top_chrome_webui_config.h"
#include "chrome/browser/ui/webui/top_chrome/webui_contents_preload_manager.h"
#include "chrome/browser/ui/webui/top_chrome/webui_contents_warmup_level_recorder.h"
#include "chrome/browser/ui/webui/webui_embedding_context.h"
#include "chrome/common/webui_url_constants.h"
#include "chrome/grit/generated_resources.h"
#include "components/feature_engagement/public/feature_constants.h"
#include "components/performance_manager/public/graph/frame_node.h"
#include "components/performance_manager/public/graph/graph_operations.h"
#include "components/performance_manager/public/graph/page_node.h"
#include "components/performance_manager/public/performance_manager.h"
#include "components/prefs/pref_service.h"
#include "components/sessions/content/session_tab_helper.h"
#include "components/signin/public/base/consent_level.h"
#include "components/signin/public/identity_manager/identity_manager.h"
#include "components/site_engagement/content/site_engagement_helper.h"
#include "components/site_engagement/content/site_engagement_service.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/visibility.h"
#include "content/public/browser/web_contents.h"
#include "ui/actions/actions.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/models/menu_model.h"
#include "ui/base/ui_base_features.h"
#include "ui/gfx/geometry/point.h"
#include "ui/views/view.h"
#include "ui/views/view_tracker.h"
#include "ui/views/view_utils.h"

namespace {

// Respond to vertical tab strip collapse by hiding the panel.
void OnVerticalTabStripAnimation(
    OrganizerPanelController* panel_controller,
    const BrowserAnimationController* animation_controller,
    BrowserAnimationUpdate update) {
  if (update != BrowserAnimationUpdate::kStarted) {
    return;
  }
  const auto motion = animation_controller->GetCurrentMotion(
      TabStripAnimations::kVerticalTabStrip);
  if (motion == TabStripAnimations::kCollapseOnHover ||
      motion == TabStripAnimations::kCollapse) {
    panel_controller->SetOrganizerVisible(false);
  }
}

// LINT.IfChange(OrganizerSection)
std::string_view GetHistogramSectionName(
    organizer_panel::mojom::SectionId section_id) {
  switch (section_id) {
    case organizer_panel::mojom::SectionId::kCrossDeviceTabs:
      return "CrossDeviceTabs";
    case organizer_panel::mojom::SectionId::kOpenTabs:
      return "OpenTabs";
    case organizer_panel::mojom::SectionId::kRecentlyClosed:
      return "RecentlyClosed";
    case organizer_panel::mojom::SectionId::kTabGroups:
      return "TabGroups";
  }
}
// LINT.ThenChange(//chrome/browser/resources/organizer_panel/organizer_list_section.ts:OrganizerSection)

bool ShouldRecordSectionMetrics(Profile& profile,
                                organizer_panel::mojom::SectionId section_id) {
  switch (section_id) {
    case organizer_panel::mojom::SectionId::kCrossDeviceTabs: {
      if (!organizer_panel::IsOrganizerPanelForeignTabsEnabled()) {
        return false;
      }
      signin::IdentityManager* const identity_manager =
          IdentityManagerFactory::GetForProfile(&profile);
      return identity_manager &&
             identity_manager->HasPrimaryAccount(signin::ConsentLevel::kSignin);
    }
    case organizer_panel::mojom::SectionId::kRecentlyClosed:
      return !profile.IsIncognitoProfile();
    case organizer_panel::mojom::SectionId::kOpenTabs:
    case organizer_panel::mojom::SectionId::kTabGroups:
      return true;
  }
}

void RecordSectionStateMetricsOnOpen(Profile& profile) {
  PrefService* const prefs = profile.GetPrefs();
  CHECK(prefs);
  for (const auto& entry : organizer::GetAllSectionStates(*prefs)) {
    if (!ShouldRecordSectionMetrics(profile, entry.section_id)) {
      continue;
    }
    const std::string_view section_name =
        GetHistogramSectionName(entry.section_id);
    base::UmaHistogramBoolean(
        base::StrCat(
            {"Tabs.Organizer.Section.", section_name, ".ExpandedStateOnOpen"}),
        entry.state.expanded);
    base::UmaHistogramBoolean(
        base::StrCat(
            {"Tabs.Organizer.Section.", section_name, ".ShowAllStateOnOpen"}),
        entry.state.show_all);
  }
}

}  // namespace

DEFINE_USER_DATA(OrganizerPanelController);

// Handles the work of moving the panel view around to the correct host based on
// browser state. This will normally be in the organizer tray view or the
// vertical tab strip region view.
class OrganizerPanelController::PanelViewManager {
 public:
  PanelViewManager(OrganizerPanelController& controller,
                   BrowserWindowInterface& browser)
      : controller_(controller), browser_(browser) {
    if (auto* const state_controller =
            tabs::VerticalTabStripStateController::From(&*browser_)) {
      auto callback =
          base::BindRepeating(&PanelViewManager::OnVerticalTabStripModeChanged,
                              base::Unretained(this));
      tab_strip_subscriptions_.emplace_back(
          state_controller->RegisterOnModeChanged(
              base::IgnoreArgs<tabs::VerticalTabStripStateController*>(
                  callback)));
      tab_strip_subscriptions_.emplace_back(
          state_controller->RegisterOnCollapseChanged(
              base::IgnoreArgs<tabs::VerticalTabStripCollapseState>(callback)));
      tab_strip_subscriptions_.emplace_back(
          state_controller->RegisterOnExpandOnHoverEnabledChanged(
              base::IgnoreArgs<bool>(callback)));
    }
  }

  void OnVerticalTabStripModeChanged() {
    if (UpdatePanelViewHost()) {
      if (controller_->IsOrganizerPanelVisible()) {
        controller_->SetOrganizerVisible(false, /*immediate=*/true);
      } else {
        controller_->NotifyStateChanged();
      }
    }
  }

  std::unique_ptr<views::View> SetPanelView(
      std::unique_ptr<views::View> panel_view) {
    const auto old_location = current_location_;
    std::unique_ptr<views::View> old_panel = RemovePanelView();
    if (panel_view) {
      AddPanelView(std::move(panel_view));
    }
    if (current_location_ != old_location) {
      controller_->NotifyStateChanged();
    }
    return old_panel;
  }

  // Maybe moves the panel between hosts if the desired host has changed.
  // Returns true if changed, false otherwise.
  bool UpdatePanelViewHost() {
    if (!panel_view_) {
      return false;
    }

    // Determine where the panel should go.
    const auto new_location =
        OrganizerPanelHost::GetPreferredLocation(*browser_);
    CHECK_NE(OrganizerPanelLocation::kNone, new_location)
        << "No new host to move panel to.";
    if (current_location_ == new_location) {
      return false;
    }

    // Determine where the panel currently is.
    auto* const current_host = OrganizerPanelHost::FromView(panel_view_.view());
    CHECK(current_host) << "No current host to move panel from.";
    DCHECK_EQ(
        OrganizerPanelHost::GetHostForLocation(*browser_, current_location_),
        current_host)
        << "Sanity check failed: Current host is not expected host.";

    // Find the new host.
    auto* const desired_host =
        OrganizerPanelHost::GetHostForLocation(*browser_, new_location);
    CHECK(desired_host) << "Browser has no panel host.";
    CHECK_NE(desired_host, current_host)
        << "Location changed but host remained the same.";

    // Move the panel.
    current_location_ = new_location;
    desired_host->SetOrganizerPanelView(current_host->TakeOrganizerPanelView());
    return true;
  }

  OrganizerPanelLocation current_location() const { return current_location_; }

 private:
  // Removes the panel view from its current host.
  std::unique_ptr<views::View> RemovePanelView() {
    auto* const panel_view = panel_view_.view();
    panel_view_.SetView(nullptr);
    current_location_ = OrganizerPanelLocation::kNone;
    if (!panel_view) {
      return nullptr;
    }
    auto* const old_host = OrganizerPanelHost::FromView(panel_view);
    CHECK(old_host) << "Panel was present but not in a host.";
    return old_host->TakeOrganizerPanelView();
  }

  // Adds the panel view to the correct host for the current browser state.
  void AddPanelView(std::unique_ptr<views::View> panel_view) {
    CHECK(panel_view);
    CHECK(!panel_view_);
    CHECK_EQ(OrganizerPanelLocation::kNone, current_location_);
    current_location_ = OrganizerPanelHost::GetPreferredLocation(*browser_);
    CHECK_NE(OrganizerPanelLocation::kNone, current_location_)
        << "Browser has no panel host";
    panel_view_.SetView(panel_view.get());
    auto* const host =
        OrganizerPanelHost::GetHostForLocation(*browser_, current_location_);
    CHECK(host) << "Panel host is missing.";
    host->SetOrganizerPanelView(std::move(panel_view));
  }

  const raw_ref<OrganizerPanelController> controller_;
  const raw_ref<BrowserWindowInterface> browser_;
  std::vector<base::CallbackListSubscription> tab_strip_subscriptions_;
  views::ViewTracker panel_view_;
  OrganizerPanelLocation current_location_ = OrganizerPanelLocation::kNone;
};

// WebContents' last-interaction timestamp excludes scroll gestures. The
// interaction observer also sees scroll begins on the selected document.
class OrganizerPanelController::TaskInputObserver
    : public content::WebContentsObserver {
 public:
  explicit TaskInputObserver(OrganizerPanelController& owner) : owner_(owner) {}

  void Track(content::WebContents* contents) { Observe(contents); }

  void DidGetUserInteraction(const blink::WebInputEvent&) override {
    auto entry = owner_->task_timing_.find(owner_->last_active_task_tab_);
    if (entry != owner_->task_timing_.end()) {
      entry->second.interacted = base::Time::Now();
    }
  }

 private:
  const raw_ref<OrganizerPanelController> owner_;
};

OrganizerPanelController::OrganizerPanelController(
    BrowserWindowInterface& browser_window,
    actions::ActionItem* root_action_item)
    : browser_window_(browser_window),
      root_action_item_(root_action_item),
      panel_view_manager_(
          std::make_unique<PanelViewManager>(*this, browser_window)),
      scoped_unowned_user_data_(browser_window.GetUnownedUserDataHost(),
                                *this) {
  if (TabStripModel* model = browser_window.GetTabStripModel()) {
    task_input_observer_ = std::make_unique<TaskInputObserver>(*this);
    model->AddObserver(this);
    UpdateTaskTabTimes(model);
    task_expiry_timer_.Start(FROM_HERE, base::Minutes(1), this,
                             &OrganizerPanelController::CheckInactiveTaskTabs);
  }
  UpdateOrganizerActionItem();

  vertical_tab_strip_animation_subscription_ =
      BrowserAnimationController::From(&browser_window)
          ->Subscribe(TabStripAnimations::kVerticalTabStrip,
                      base::BindRepeating(&OnVerticalTabStripAnimation,
                                          base::Unretained(this)));
}

void OrganizerPanelController::OnTabStripModelChanged(
    TabStripModel* model,
    const TabStripModelChange& change,
    const TabStripSelectionChange& selection) {
  UpdateTaskTabTimes(model);
}

void OrganizerPanelController::UpdateTaskTabTimes(TabStripModel* model) {
  const base::Time now = base::Time::Now();
  std::set<int> open;
  int active = -1;
  for (int i = 0; i < model->count(); ++i) {
    const int id =
        sessions::SessionTabHelper::IdForTab(model->GetWebContentsAt(i)).id();
    open.insert(id);
    task_timing_.try_emplace(id, TaskTabTiming{now, base::Time(), now});
    if (i == model->active_index()) {
      active = id;
    }
  }
  if (active != last_active_task_tab_) {
    if (auto it = task_timing_.find(last_active_task_tab_);
        it != task_timing_.end()) {
      it->second.interacted = now;
    }
    if (active != -1) {
      auto& timing = task_timing_.at(active);
      timing.visited = now;
      timing.interacted = now;
    }
    last_active_task_tab_ = active;
  }
  task_input_observer_->Track(model->GetActiveWebContents());
  std::erase_if(restored_edited_documents_,
                [&](const auto& pair) { return !open.contains(pair.first); });
  std::erase_if(task_timing_,
                [&](const auto& pair) { return !open.contains(pair.first); });
}

bool OrganizerPanelController::HasTaskInputProtection(
    int id,
    content::WebContents* contents) {
  // A fresh renderer has no input events for text restored by session restore.
  // Keep the old edit flag until the first restored document is replaced.
  if (auto entry = restored_edited_documents_.find(id);
      entry != restored_edited_documents_.end()) {
    auto* frame = contents->GetPrimaryMainFrame();
    if (contents->GetController().NeedsReload() || contents->IsLoading() ||
        !frame->IsRenderFrameLive() ||
        frame->GetLastCommittedURL().is_empty()) {
      return true;
    }
    const auto& document = frame->GetDocumentToken().value();
    if (!entry->second) {
      entry->second = document;
    }
    if (*entry->second == document) {
      return true;
    }
    restored_edited_documents_.erase(entry);
  }
  auto page =
      performance_manager::PerformanceManager::GetPrimaryPageNodeForWebContents(
          contents);
  return (page && (page->HadUserEdits() || page->HadFormInteraction())) ||
         contents->NeedToFireBeforeUnload();
}

OrganizerPanelController::TaskTabTiming
OrganizerPanelController::GetTaskTabTiming(int id) const {
  auto it = task_timing_.find(id);
  return it == task_timing_.end() ? TaskTabTiming{} : it->second;
}

namespace {

// One session command has a 16-bit length. Store large windows in pieces
// and validate the manifest before restoring a partially written session.
constexpr size_t kTaskChunkBytes = 56 * 1024;
constexpr size_t kMaxTaskPlacementBytes = 4 * 1024 * 1024;
constexpr char kTaskSessionKey[] = "task_sidebar";

std::string TaskChunkKey(size_t index) {
  return base::StrCat({kTaskSessionKey, ".", base::NumberToString(index)});
}

std::string ReadTaskSessionData(
    const std::map<std::string, std::string>& data) {
  auto entry = data.find(kTaskSessionKey);
  if (entry == data.end()) {
    return {};
  }
  if (!entry->second.starts_with("chunks ")) {
    return entry->second;
  }
  const auto separator = entry->second.find(' ', 7);
  size_t size = 0;
  if (separator == std::string::npos ||
      !base::StringToSizeT(
          std::string_view(entry->second).substr(7, separator - 7), &size) ||
      size <= kTaskChunkBytes || size > kMaxTaskPlacementBytes) {
    return {};
  }
  std::string placement;
  placement.reserve(size);
  for (size_t offset = 0; offset < size; offset += kTaskChunkBytes) {
    auto part = data.find(TaskChunkKey(offset / kTaskChunkBytes));
    if (part == data.end() ||
        part->second.size() != std::min(kTaskChunkBytes, size - offset)) {
      return {};
    }
    placement.append(part->second);
  }
  if (base::NumberToString(base::PersistentHash(placement)) !=
      entry->second.substr(separator + 1)) {
    return {};
  }
  return placement;
}
}  // namespace

void OrganizerPanelController::WriteTaskSessionData(
    base::FunctionRef<void(const std::string&, const std::string&)> write)
    const {
  if (task_placement_.empty()) {
    return;
  }
  if (task_placement_.size() <= kTaskChunkBytes) {
    write(kTaskSessionKey, task_placement_);
    return;
  }
  for (size_t offset = 0; offset < task_placement_.size();
       offset += kTaskChunkBytes) {
    write(TaskChunkKey(offset / kTaskChunkBytes),
          task_placement_.substr(offset, kTaskChunkBytes));
  }
  write(kTaskSessionKey,
        base::StrCat(
            {"chunks ", base::NumberToString(task_placement_.size()), " ",
             base::NumberToString(base::PersistentHash(task_placement_))}));
}

void OrganizerPanelController::RestoreTaskPlacement(
    const std::map<std::string, std::string>& extra_data,
    const std::map<int, int>& restored_ids) {
  auto state = base::JSONReader::ReadDict(ReadTaskSessionData(extra_data),
                                          base::JSON_PARSE_RFC);
  if (!state || state->FindInt("version") != 1) {
    return;
  }
  auto* tabs = state->FindList("tabs");
  if (!tabs) {
    return;
  }
  base::ListValue restored;
  for (auto& entry : *tabs) {
    auto* tab = entry.GetIfDict();
    if (!tab) {
      continue;
    }
    const auto mapped = restored_ids.find(tab->FindInt("id").value_or(-1));
    if (mapped == restored_ids.end()) {
      continue;
    }
    const int id = mapped->second;
    tab->Set("id", id);
    if (tab->FindBool("inputProtected").value_or(false)) {
      restored_edited_documents_[id] = std::nullopt;
    }
    auto& timing = task_timing_[id];
    if (auto opened = tab->FindDouble("opened")) {
      timing.opened = base::Time::FromMillisecondsSinceUnixEpoch(*opened);
    }
    if (id != last_active_task_tab_) {
      timing.visited = base::Time::FromMillisecondsSinceUnixEpoch(
          tab->FindDouble("visited").value_or(0));
      if (auto interacted = tab->FindDouble("interacted")) {
        timing.interacted =
            base::Time::FromMillisecondsSinceUnixEpoch(*interacted);
      }
    }
    restored.Append(std::move(entry));
  }
  state->Set("tabs", std::move(restored));
  // The rejection is specific to the same set of open tabs. Rekey it with
  // the placements, and drop ideas whose original members were not restored.
  base::ListValue dismissed;
  if (const auto* keys = state->FindList("dismissed")) {
    for (const auto& entry : *keys) {
      if (!entry.is_string()) {
        continue;
      }
      auto key =
          base::JSONReader::ReadList(entry.GetString(), base::JSON_PARSE_RFC);
      if (!key || key->size() != 2 || !(*key)[0].is_string() ||
          !(*key)[1].is_list()) {
        continue;
      }
      const auto& ids = (*key)[1].GetList();
      std::set<int> new_ids;
      for (const auto& value : ids) {
        auto it = restored_ids.find(value.GetIfInt().value_or(-1));
        if (it != restored_ids.end()) {
          new_ids.insert(it->second);
        }
      }
      if (new_ids.size() == ids.size()) {
        base::ListValue sorted;
        for (int id : new_ids) {
          sorted.Append(id);
        }
        (*key)[1] = base::Value(std::move(sorted));
        if (auto encoded = base::WriteJson(*key)) {
          dismissed.Append(std::move(*encoded));
        }
      }
    }
  }
  state->Set("dismissed", std::move(dismissed));
  if (auto json = base::WriteJson(*state)) {
    SetTaskPlacement(*json);
  }
}

void OrganizerPanelController::CheckInactiveTaskTabs() {
  auto* model = browser_window_->GetTabStripModel();
  if (task_placement_.empty() || model->closing_all() ||
      SessionRestore::IsRestoring(browser_window_->GetProfile())) {
    return;
  }
  auto state =
      base::JSONReader::ReadDict(task_placement_, base::JSON_PARSE_RFC);
  if (!state || state->FindInt("version") != 1) {
    return;
  }
  const auto* groups = state->FindList("groups");
  const auto* placements = state->FindList("tabs");
  if (!groups || !placements) {
    return;
  }
  std::map<std::string, bool> pinned_groups;
  for (const auto& entry : *groups) {
    const auto* group = entry.GetIfDict();
    if (group && group->FindString("id")) {
      pinned_groups[*group->FindString("id")] =
          group->FindBool("pinned").value_or(true);
    }
  }
  std::map<int, const base::DictValue*> by_id;
  for (const auto& entry : *placements) {
    const auto* tab = entry.GetIfDict();
    if (tab && tab->FindInt("id")) {
      by_id[*tab->FindInt("id")] = tab;
    }
  }
  const auto now = base::Time::Now();
  auto indicator = MediaCaptureDevicesDispatcher::GetInstance()
                       ->GetMediaStreamCaptureIndicator();
  const auto window = browser_window_->GetWeakPtr();
  const auto revision = task_placement_revision_;
  std::vector<base::WeakPtr<content::WebContents>> candidates;
  for (int i = model->count() - 1; i >= 0; --i) {
    if (i != model->active_index() && !model->IsTabPinned(i)) {
      candidates.push_back(model->GetWebContentsAt(i)->GetWeakPtr());
    }
  }
  for (const auto& candidate : candidates) {
    auto* contents = candidate.get();
    if (!contents) {
      continue;
    }
    const int id = sessions::SessionTabHelper::IdForTab(contents).id();
    const auto found = by_id.find(id);
    if (found == by_id.end()) {
      continue;
    }
    const auto& placement = *found->second;
    if (placement.FindBool("pinned").value_or(true)) {
      continue;
    }
    const std::string* group = placement.FindString("group");
    if (group &&
        (!pinned_groups.contains(*group) || pinned_groups.at(*group))) {
      continue;
    }
    auto saved_time = placement.FindDouble("interacted");
    if (!saved_time || *saved_time <= 0) {
      continue;
    }
    base::Time interacted =
        std::max(GetTaskTabTiming(id).interacted,
                 base::Time::FromMillisecondsSinceUnixEpoch(*saved_time));
    auto last_input = contents->GetLastInteractionTimeTicks();
    if (!last_input.is_null()) {
      interacted =
          std::max(interacted, now - (base::TimeTicks::Now() - last_input));
    }
    if (now - interacted < (group ? base::Hours(72) : base::Hours(24))) {
      continue;
    }
    const int i = model->GetIndexOfWebContents(contents);
    if (i == TabStripModel::kNoTab || i == model->active_index() ||
        model->IsTabPinned(i)) {
      continue;
    }
    // A restored tab can exist before its renderer, form state and media
    // indicators are ready. Retry on the next sweep once the document is live.
    auto page = performance_manager::PerformanceManager::
        GetPrimaryPageNodeForWebContents(contents);
    if (!page || contents->IsBeingDestroyed() || contents->IsLoading() ||
        !contents->GetPrimaryMainFrame()->IsRenderFrameLive() ||
        contents->GetController().NeedsReload() ||
        page->GetLoadingState() ==
            performance_manager::PageNode::LoadingState::kLoadingNotStarted ||
        !performance_manager::GraphOperations::VisitFrameTreePreOrder(
            page.get(),
            [](const performance_manager::FrameNode* frame) {
              return !frame->IsCapturingMediaStream();
            }) ||
        HasTaskInputProtection(id, contents) ||
        contents->IsCurrentlyAudible() || page->IsAudible() ||
        contents->IsBeingCaptured() || !indicator ||
        indicator->IsCapturingUserMedia(contents) ||
        indicator->IsCapturingDisplay(contents) ||
        indicator->IsCapturingWindow(contents) ||
        indicator->IsCapturingTab(contents)) {
      continue;
    }
    model->CloseWebContentsAt(i, CLOSE_CREATE_HISTORICAL_TAB);
    // Observers can destroy or rearrange other tabs, or change their groups.
    // The next candidate is checked against its live index and page signals.
    if (!window || From(window.get()) != this || model->closing_all() ||
        task_placement_revision_ != revision) {
      return;
    }
  }
}

void OrganizerPanelController::SetTaskPlacement(const std::string& placement) {
  if (task_placement_ == placement ||
      (browser_window_->GetTabStripModel() &&
       browser_window_->GetTabStripModel()->closing_all())) {
    return;
  }
  task_placement_ = placement;
  ++task_placement_revision_;
  if (auto* service =
          SessionServiceFactory::GetForProfile(browser_window_->GetProfile())) {
    WriteTaskSessionData([&](const std::string& key, const std::string& value) {
      service->AddWindowExtraData(browser_window_->GetSessionID(), key.c_str(),
                                  value);
    });
  }
}

OrganizerPanelController::~OrganizerPanelController() {
  TabStripModelObserver::StopObservingAll(this);
  if (is_visible_) {
    RecordCloseMetrics();
  }
}

// static
OrganizerPanelController* OrganizerPanelController::From(
    BrowserWindowInterface* browser_window) {
  return Get(browser_window->GetUnownedUserDataHost());
}

bool OrganizerPanelController::IsOrganizerPanelVisible() const {
  return is_visible_;
}

bool OrganizerPanelController::IsOrganizerPanelEmbeddedInVerticalTabStrip()
    const {
  return IsOrganizerPanelVisible() &&
         (GetCurrentOrganizerPanelLocation() ==
              OrganizerPanelLocation::kVerticalTabStrip ||
          (GetCurrentOrganizerPanelLocation() ==
               OrganizerPanelLocation::kNone &&
           OrganizerPanelHost::GetPreferredLocation(*browser_window_) ==
               OrganizerPanelLocation::kVerticalTabStrip));
}

void OrganizerPanelController::SetOrganizerVisible(bool visible,
                                                   bool immediate) {
  if (is_visible_ == visible) {
    if (immediate && !visible) {
      BrowserAnimationController::From(&*browser_window_)
          ->Reset(OrganizerPanelAnimations::kOrganizerPanel);
    }
    return;
  }

  if (visible && BrowserWindowFullscreenController::IsLockedFullscreen(
                     &*browser_window_)) {
    return;
  }

  if (auto* const vertical_tabs =
          tabs::VerticalTabStripStateController::From(&*browser_window_);
      visible && vertical_tabs && vertical_tabs->IsResizing()) {
    // Cannot show during vertical tab strip resize.
    return;
  }

  is_visible_ = visible;
  base::RecordAction(base::UserMetricsAction(
      is_visible_ ? "OrganizerPanel.Open" : "OrganizerPanel.Close"));
  if (is_visible_) {
    close_action_ = OrganizerPanelCloseAction::kNoAction;
    num_tabs_closed_ = 0;
    displayed_timer_.emplace();
    if (auto* const interface =
            BrowserUserEducationInterface::From(&*browser_window_)) {
      const base::Feature& iph_feature =
          feature_engagement::kIPH_VerticalTabsTabGroupsInOrganizerFeature;
      if (interface->IsFeaturePromoActive(iph_feature)) {
        interface->NotifyFeaturePromoFeatureUsed(
            iph_feature, FeaturePromoFeatureUsedAction::kClosePromoIfPresent);
      } else if (interface->IsFeaturePromoQueued(iph_feature)) {
        interface->AbortFeaturePromo(iph_feature);
      }
    }
    visual_state_weak_factory_.InvalidateWeakPtrs();
    const base::TimeTicks show_trigger_time = base::TimeTicks::Now();
    if (const std::optional<WebUIContentsWarmupLevel> warmup_level =
            UpdatePanelWebContents()) {
      pending_show_metric_ =
          PendingShowMetric{show_trigger_time, *warmup_level};
    } else {
      pending_show_metric_.reset();
    }
    Profile* const profile = browser_window_->GetProfile();
    CHECK(profile);
    RecordSectionStateMetricsOnOpen(*profile);
  } else {
    RecordCloseMetrics();
    pending_show_metric_.reset();
    visual_state_weak_factory_.InvalidateWeakPtrs();
  }
  if (immediate) {
    BrowserAnimationController::From(&*browser_window_)
        ->Reset(OrganizerPanelAnimations::kOrganizerPanel, GetTargetMotion());
  } else {
    BrowserAnimationController::From(&*browser_window_)
        ->Start(OrganizerPanelAnimations::kOrganizerPanel, GetTargetMotion());
  }

  NotifyStateChanged();
}

void OrganizerPanelController::SetCloseAction(
    OrganizerPanelCloseAction action) {
  if (!is_visible_) {
    return;
  }
  close_action_ = action;
}

void OrganizerPanelController::IncrementNumTabsClosed(uint32_t count) {
  if (!is_visible_) {
    return;
  }
  num_tabs_closed_ = base::ClampAdd<int>(num_tabs_closed_, count);
}

std::optional<base::TimeDelta> OrganizerPanelController::GetDisplayedDuration()
    const {
  if (!is_visible_ || !displayed_timer_.has_value()) {
    return std::nullopt;
  }
  return displayed_timer_->Elapsed();
}

void OrganizerPanelController::RecordCloseMetrics() {
  base::UmaHistogramEnumeration("Tabs.Organizer.CloseAction", close_action_);
  base::UmaHistogramCounts100("Tabs.Organizer.NumTabsClosedPerInstance",
                              num_tabs_closed_);
  if (displayed_timer_.has_value()) {
    base::UmaHistogramMediumTimes("Tabs.Organizer.PanelDisplayedDuration",
                                  displayed_timer_->Elapsed());
    displayed_timer_.reset();
  }
  close_action_ = OrganizerPanelCloseAction::kNoAction;
  num_tabs_closed_ = 0;
}

OrganizerPanelLocation
OrganizerPanelController::GetCurrentOrganizerPanelLocation() const {
  return panel_view_manager_->current_location();
}

BrowserAnimationMotion OrganizerPanelController::GetTargetMotion() const {
  bool vts_enabled = false;
  if (auto* const vts_controller =
          tabs::VerticalTabStripStateController::From(&*browser_window_)) {
    vts_enabled = vts_controller->ShouldDisplayVerticalTabs();
  }
  if (vts_enabled) {
    if (panel_view_manager_->current_location() ==
        OrganizerPanelLocation::kVerticalTabStrip) {
      return is_visible_ ? OrganizerPanelAnimations::kShowInVerticalTabs
                         : OrganizerPanelAnimations::kHideInVerticalTabs;
    }
    return is_visible_ ? OrganizerPanelAnimations::kShowExpandFromVerticalTabs
                       : OrganizerPanelAnimations::kHideExpandFromVerticalTabs;
  }
  return is_visible_ ? OrganizerPanelAnimations::kShowInTray
                     : OrganizerPanelAnimations::kHideInTray;
}

base::CallbackListSubscription OrganizerPanelController::RegisterOnStateChanged(
    StateChangedCallback callback) {
  return on_state_changed_callback_list_.Add(std::move(callback));
}

content::WebContents* OrganizerPanelController::EnsureWebContentsCreated() {
  if (web_contents_) {
    return web_contents_.get();
  }

  auto* const preload_manager = WebUIContentsPreloadManager::GetInstance();
  CHECK(preload_manager);
  WebUIContentsPreloadManager::RequestResult result = preload_manager->Request(
      GURL(chrome::kChromeUIOrganizerPanelURL), browser_window_->GetProfile());
  web_contents_ = std::move(result.web_contents);
  Observe(web_contents_.get());
  AttachEmbedder();
  webui::SetBrowserWindowInterface(web_contents_.get(), &*browser_window_);
  // If preloaded WebContents finished loading without being hidden (e.g. when
  // kPreloadTopChromeWebUIHideWhenReady is disabled), hide it before attaching
  // to the panel view so showing the panel triggers the hidden -> visible
  // transition in WebUI.
  if (result.is_ready_to_show &&
      web_contents_->GetVisibility() != content::Visibility::HIDDEN) {
    web_contents_->WasHidden();
  }
  web_contents_->SetSupportsDraggableRegions(true);
  if (site_engagement::SiteEngagementService::IsEnabled()) {
    site_engagement_helper_ =
        std::make_unique<site_engagement::SiteEngagementService::Helper>(
            web_contents_.get());
  }
  return web_contents_.get();
}

void OrganizerPanelController::RegisterPanelView(
    OrganizerPanelView* panel_view) {
  CHECK(!panel_view_);
  CHECK(!is_visible_);
  panel_view_ = panel_view;
}

void OrganizerPanelController::UnregisterPanelView(
    OrganizerPanelView* panel_view) {
  CHECK_EQ(panel_view_, panel_view);
  panel_view_ = nullptr;
}

void OrganizerPanelController::ShowUI() {
  if (!pending_show_metric_.has_value() || !is_visible_ || !panel_view_ ||
      !web_contents_) {
    return;
  }
  const PendingShowMetric pending_show = *pending_show_metric_;
  pending_show_metric_.reset();
  web_contents_->GetPrimaryMainFrame()->InsertVisualStateCallback(
      base::BindOnce(&OrganizerPanelController::RecordTimeToShow,
                     visual_state_weak_factory_.GetWeakPtr(), pending_show));
}

void OrganizerPanelController::CloseUI() {
  SetOrganizerVisible(false);
}

// Context menus are triggered directly by OrganizerPanelPageHandler rather than
// through TopChromeWebUIController::Embedder.
void OrganizerPanelController::ShowContextMenu(
    gfx::Point point,
    std::unique_ptr<ui::MenuModel> menu_model) {}

void OrganizerPanelController::HideContextMenu() {}

void OrganizerPanelController::PrimaryPageChanged(content::Page& page) {
  AttachEmbedder();
}

void OrganizerPanelController::AttachEmbedder() {
  if (!web_contents_ ||
      web_contents_->GetPrimaryMainFrame()->IsErrorDocument()) {
    return;
  }
  content::WebUI* const web_ui = web_contents_->GetWebUI();
  if (!web_ui || !web_ui->GetController()) {
    return;
  }
  if (TopChromeWebUIConfig::From(web_contents_->GetBrowserContext(),
                                 web_contents_->GetLastCommittedURL())) {
    static_cast<TopChromeWebUIController*>(web_ui->GetController())
        ->set_embedder(embedder_weak_factory_.GetWeakPtr());
  }
}

void OrganizerPanelController::RecordTimeToShow(PendingShowMetric pending_show,
                                                bool visual_state_updated) {
  if (!visual_state_updated || !is_visible_) {
    return;
  }
  const base::TimeDelta time_to_show =
      base::TimeTicks::Now() - pending_show.trigger_time;
  base::UmaHistogramMediumTimes("Tabs.Organizer.TimeToShow", time_to_show);
  base::UmaHistogramMediumTimes(
      base::StrCat(
          {"Tabs.Organizer.TimeToShow.", ToString(pending_show.warmup_level)}),
      time_to_show);
}

std::optional<WebUIContentsWarmupLevel>
OrganizerPanelController::UpdatePanelWebContents() {
  if (!is_visible_ || !panel_view_) {
    return std::nullopt;
  }
  if (web_contents_) {
    const bool already_visible =
        web_contents_->GetVisibility() == content::Visibility::VISIBLE;
    panel_view_->AttachWebContents(web_contents_.get());
    return (already_visible || web_contents_->IsCrashed())
               ? std::nullopt
               : std::make_optional(
                     WebUIContentsWarmupLevel::kReshowingWebContents);
  }
  WebUIContentsWarmupLevelRecorder warmup_level_recorder;
  warmup_level_recorder.BeforeContentsCreation();
  content::WebContents* const contents = EnsureWebContentsCreated();
  if (!contents) {
    return std::nullopt;
  }
  warmup_level_recorder.AfterContentsCreation(contents);
  panel_view_->AttachWebContents(contents);
  return warmup_level_recorder.GetWarmupLevel();
}

std::unique_ptr<views::View> OrganizerPanelController::SetPanelView(
    base::PassKey<BrowserView>,
    std::unique_ptr<views::View> panel_view) {
  return panel_view_manager_->SetPanelView(std::move(panel_view));
}

std::unique_ptr<views::View> OrganizerPanelController::SetPanelViewForTesting(
    std::unique_ptr<views::View> panel_view) {
  return panel_view_manager_->SetPanelView(std::move(panel_view));
}

void OrganizerPanelController::NotifyStateChanged() {
  UpdateOrganizerActionItem();
  on_state_changed_callback_list_.Notify(this);
}

void OrganizerPanelController::UpdateOrganizerActionItem() {
  actions::ActionItem* organizer_action =
      actions::ActionManager::Get().FindAction(kActionToggleOrganizerPanel,
                                               root_action_item_);
  if (!organizer_action) {
    return;
  }

  const bool is_panel_in_vertical_strip =
      IsOrganizerPanelEmbeddedInVerticalTabStrip();
  const auto& text = is_panel_in_vertical_strip
                         ? IDS_ORGANIZER_PANEL_CLOSE_TAB_SEARCH
                         : IDS_TAB_SEARCH_MENU;
  const std::u16string title_and_tooltip =
      chrome::GetCleanText(l10n_util::GetStringUTF16(text));
  organizer_action->SetText(title_and_tooltip);
  organizer_action->SetTooltipText(title_and_tooltip);

  const gfx::VectorIcon& icon =
      is_panel_in_vertical_strip
          ? (features::IsRoundedIconsEnabled() ? kCloseSmallIcon
                                               : kCloseChromeRefreshOldIcon)
          : (features::IsRoundedIconsEnabled() ? kManageSearchIcon
                                               : kTabSearchTabStripOldIcon);
  organizer_action->SetImage(
      ui::ImageModel::FromVectorIcon(icon, ui::kColorIcon));
}
