// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/organizer_panel/organizer_panel_page_handler.h"

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

#include "base/check.h"
#include "base/containers/flat_map.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/metrics/histogram_functions.h"
#include "base/strings/strcat.h"
#include "base/strings/utf_string_conversions.h"
#include "base/time/time.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/tabs/organizer/organizer_panel_controller.h"
#include "chrome/browser/ui/tabs/organizer/organizer_prefs.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/views/tabs/organizer/organizer_panel_host.h"
#include "chrome/browser/ui/webui/top_chrome/top_chrome_web_ui_controller.h"
#include "chrome/browser/ui/webui/webui_embedding_context.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_service.h"
#include "components/sessions/content/session_tab_helper.h"
#include "components/tabs/public/tab_interface.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/web_contents.h"
#include "net/base/load_flags.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/shared_url_loader_factory.h"
#include "services/network/public/cpp/simple_url_loader.h"

namespace {

bool IsSelectedTaskModel(BrowserWindowInterface* window,
                         int32_t window_id,
                         const std::string& model) {
  if (!window || window->GetSessionID().id() != window_id || model.empty()) {
    return false;
  }
  auto* controller = OrganizerPanelController::From(window);
  if (!controller) {
    return false;
  }
  auto state = base::JSONReader::ReadDict(controller->task_placement(),
                                          base::JSON_PARSE_RFC);
  const auto* selected = state ? state->FindString("model") : nullptr;
  return selected && *selected == model;
}

void FetchOllama(Profile* profile,
                 const GURL& endpoint,
                 std::optional<std::string> body,
                 base::OnceCallback<void(const std::string&)> callback) {
  constexpr auto annotation =
      net::DefineNetworkTrafficAnnotation("task_sidebar_local_ollama", R"(
      semantics {
        sender: "Task sidebar"
        description: "Lists local language models or groups tabs with the chosen local model."
        trigger: "Opening the model picker, or grouping tabs after choosing a model."
        data: "Tab titles, domains, paths, opening times, opener relationships and group labels."
        destination: LOCAL
      }
      policy {
        cookies_allowed: NO
        setting: "Choose an empty model in the task sidebar to disable grouping."
        policy_exception_justification: "Loopback service explicitly selected by the user."
      })");
  auto request = std::make_unique<network::ResourceRequest>();
  request->url = endpoint;
  request->load_flags = net::LOAD_BYPASS_PROXY | net::LOAD_DISABLE_CACHE;
  request->credentials_mode = network::mojom::CredentialsMode::kOmit;
  request->redirect_mode = network::mojom::RedirectMode::kError;
  request->method = body ? "POST" : "GET";
  auto loader =
      network::SimpleURLLoader::Create(std::move(request), annotation);
  if (body) {
    loader->AttachStringForUpload(std::move(*body), "application/json");
  }
  loader->SetTimeoutDuration(base::Minutes(2));
  auto* raw_loader = loader.get();
  raw_loader->DownloadToString(
      profile->GetDefaultStoragePartition()
          ->GetURLLoaderFactoryForBrowserProcess()
          .get(),
      base::BindOnce(
          [](std::unique_ptr<network::SimpleURLLoader>,
             base::OnceCallback<void(const std::string&)> done,
             std::optional<std::string> reply) {
            std::move(done).Run(reply.value_or(""));
          },
          std::move(loader), std::move(callback)),
      2 * 1024 * 1024);
}

// LINT.IfChange(OrganizerAction)
std::string_view ActionToString(organizer_panel::mojom::Action action) {
  switch (action) {
    case organizer_panel::mojom::Action::kCloseTab:
      return "CloseTab";
    case organizer_panel::mojom::Action::kOpenCrossDeviceTab:
      return "OpenCrossDeviceTab";
    case organizer_panel::mojom::Action::kOpenRecentlyClosedEntry:
      return "OpenRecentlyClosedEntry";
    case organizer_panel::mojom::Action::kOpenTabGroup:
      return "OpenTabGroup";
    case organizer_panel::mojom::Action::kSwitchTab:
      return "SwitchTab";
  }
}
// LINT.ThenChange(//chrome/browser/ui/webui/organizer_panel/organizer_panel.mojom:OrganizerAction)

}  // namespace

OrganizerPanelPageHandler::OrganizerPanelPageHandler(
    mojo::PendingReceiver<organizer_panel::mojom::PageHandler> receiver,
    mojo::PendingRemote<organizer_panel::mojom::Page> page,
    content::WebContents* web_contents,
    TopChromeWebUIController* webui_controller)
    : receiver_(this, std::move(receiver)),
      page_(std::move(page)),
      web_contents_(web_contents),
      webui_controller_(webui_controller),
      profile_(Profile::FromBrowserContext(
          web_contents ? web_contents->GetBrowserContext() : nullptr)) {
  CHECK(webui_controller_);
  CHECK(web_contents_);
  CHECK(profile_);
  pref_change_registrar_.Init(&GetPrefs());
  auto pref_changed_callback =
      base::BindRepeating(&OrganizerPanelPageHandler::OnSectionsStateChanged,
                          base::Unretained(this));
  pref_change_registrar_.Add(prefs::kOrganizerPanelSectionsExpanded,
                             pref_changed_callback);
  pref_change_registrar_.Add(prefs::kOrganizerPanelSectionsShowAll,
                             pref_changed_callback);

  browser_window_changed_subscription_ =
      webui::RegisterBrowserWindowInterfaceChanged(
          web_contents_,
          base::BindRepeating(
              &OrganizerPanelPageHandler::OnBrowserWindowInterfaceChanged,
              base::Unretained(this)));
  OnBrowserWindowInterfaceChanged();
}

OrganizerPanelPageHandler::~OrganizerPanelPageHandler() = default;

void OrganizerPanelPageHandler::ListLocalModels(
    ListLocalModelsCallback callback) {
  auto* window = webui::GetBrowserWindowInterface(web_contents_);
  if (!window) {
    std::move(callback).Run("");
    return;
  }
  FetchOllama(window->GetProfile(), GURL("http://127.0.0.1:11434/api/tags"),
              std::nullopt, std::move(callback));
}

void OrganizerPanelPageHandler::QueryLocalModel(
    int32_t window_id,
    const std::string& model,
    const std::string& instruction,
    const std::string& metadata,
    const std::string& schema_text,
    QueryLocalModelCallback callback) {
  auto* window = webui::GetBrowserWindowInterface(web_contents_);
  if (!IsSelectedTaskModel(window, window_id, model) || model.size() > 256 ||
      instruction.size() > 8192 || metadata.size() > 1024 * 1024 ||
      schema_text.size() > 1024 * 1024) {
    std::move(callback).Run("");
    return;
  }
  base::DictValue body;
  body.Set("model", model);
  body.Set("system", instruction);
  body.Set("prompt",
           base::StrCat({"Organize these tabs. Identify the specific shared "
                         "task and exclude singletons. Input:\n",
                         metadata}));
  body.Set("stream", false);
  body.Set("think", false);
  body.Set("options", base::DictValue().Set("temperature", 0));
  auto schema = base::JSONReader::ReadDict(schema_text, base::JSON_PARSE_RFC);
  if (!schema) {
    std::move(callback).Run("");
    return;
  }
  body.Set("format", std::move(*schema));
  auto request = base::WriteJson(body);
  base::DictValue selection;
  selection.Set("model", model);
  auto show_request = base::WriteJson(selection);
  if (!request || !show_request) {
    std::move(callback).Run("");
    return;
  }
  FetchOllama(window->GetProfile(), GURL("http://127.0.0.1:11434/api/show"),
              std::move(show_request),
              base::BindOnce(&OrganizerPanelPageHandler::OnLocalModelDetails,
                             weak_factory_.GetWeakPtr(), window_id, model,
                             std::move(*request), std::move(callback)));
}

void OrganizerPanelPageHandler::OnLocalModelDetails(
    int32_t window_id,
    const std::string& model,
    std::string request,
    QueryLocalModelCallback callback,
    const std::string& response) {
  auto* window = webui::GetBrowserWindowInterface(web_contents_);
  const auto details =
      base::JSONReader::ReadDict(response, base::JSON_PARSE_RFC);
  // A local Ollama server can also host aliases to cloud models. Only send
  // tab metadata after the selected model resolves to local weights.
  if (!IsSelectedTaskModel(window, window_id, model) || !details ||
      details->contains("remote_model") || details->contains("remote_host") ||
      !details->FindDict("model_info") ||
      details->FindDict("model_info")->empty()) {
    std::move(callback).Run("");
    return;
  }
  FetchOllama(window->GetProfile(), GURL("http://127.0.0.1:11434/api/generate"),
              std::move(request), std::move(callback));
}

void OrganizerPanelPageHandler::GetTaskSnapshot(
    GetTaskSnapshotCallback callback) {
  auto* window = webui::GetBrowserWindowInterface(web_contents_);
  if (!window || window->GetType() != BrowserWindowInterface::TYPE_NORMAL ||
      !OrganizerPanelController::From(window)) {
    std::move(callback).Run(nullptr);
    return;
  }
  auto* controller = OrganizerPanelController::From(window);
  auto snapshot = organizer_panel::mojom::TaskSnapshot::New();
  snapshot->window_id = window->GetSessionID().id();
  snapshot->placement = controller->task_placement();
  auto* strip = window->GetTabStripModel();
  for (int i = 0; i < strip->count(); ++i) {
    auto* contents = strip->GetWebContentsAt(i);
    auto tab = organizer_panel::mojom::TaskTab::New();
    tab->id = sessions::SessionTabHelper::IdForTab(contents).id();
    tab->title = base::UTF16ToUTF8(contents->GetTitle());
    const GURL& url = contents->GetLastCommittedURL();
    if (url.SchemeIsHTTPOrHTTPS()) {
      // Only export host and path. Credentials, query and fragment stay in
      // the browser process.
      tab->url = base::StrCat({url.scheme(), "://", url.host(), url.path()});
    }
    const auto* opener = strip->GetOpenerOfTabAt(i);
    tab->opener =
        opener
            ? sessions::SessionTabHelper::IdForTab(opener->GetContents()).id()
            : -1;
    const auto timing = controller->GetTaskTabTiming(tab->id);
    tab->opened = timing.opened.InMillisecondsFSinceUnixEpoch();
    tab->visited = timing.visited.InMillisecondsFSinceUnixEpoch();
    tab->interacted = timing.interacted.InMillisecondsFSinceUnixEpoch();
    const auto last_input = contents->GetLastInteractionTimeTicks();
    if (!last_input.is_null()) {
      tab->interacted =
          std::max(tab->interacted,
                   (base::Time::Now() - (base::TimeTicks::Now() - last_input))
                       .InMillisecondsFSinceUnixEpoch());
    }
    tab->input_protected =
        controller->HasTaskInputProtection(tab->id, contents);
    tab->active = i == strip->active_index();
    snapshot->tabs.push_back(std::move(tab));
  }
  std::move(callback).Run(std::move(snapshot));
}

void OrganizerPanelPageHandler::SaveTaskPlacement(
    int32_t window_id,
    const std::string& placement) {
  auto* window = webui::GetBrowserWindowInterface(web_contents_);
  if (window && window->GetSessionID().id() == window_id &&
      placement.size() <= 4 * 1024 * 1024) {
    if (auto* controller = OrganizerPanelController::From(window)) {
      controller->SetTaskPlacement(placement);
    }
  }
}

void OrganizerPanelPageHandler::ActivateTaskTab(int32_t window_id,
                                                int32_t tab_id) {
  auto* window = webui::GetBrowserWindowInterface(web_contents_);
  if (!window || window->GetSessionID().id() != window_id) {
    return;
  }
  auto* strip = window->GetTabStripModel();
  for (int i = 0; i < strip->count(); ++i) {
    if (sessions::SessionTabHelper::IdForTab(strip->GetWebContentsAt(i)).id() ==
        tab_id) {
      strip->ActivateTabAt(i);
      return;
    }
  }
}

void OrganizerPanelPageHandler::ShowUI() {
  if (auto embedder = webui_controller_->embedder()) {
    embedder->ShowUI();
  }
}

void OrganizerPanelPageHandler::ClosePanel() {
  BrowserWindowInterface* browser =
      webui::GetBrowserWindowInterface(web_contents_);
  if (!browser || browser->GetType() != BrowserWindowInterface::TYPE_NORMAL) {
    return;
  }

  auto* controller = OrganizerPanelController::From(browser);
  CHECK(controller);
  controller->SetOrganizerVisible(false);
}

void OrganizerPanelPageHandler::GetSectionState(
    organizer_panel::mojom::SectionId section_id,
    GetSectionStateCallback callback) {
  const organizer::SectionState state =
      organizer::GetSectionState(GetPrefs(), section_id);
  std::move(callback).Run(organizer_panel::mojom::SectionState::New(
      state.expanded, state.show_all));
}

void OrganizerPanelPageHandler::SetSectionExpanded(
    organizer_panel::mojom::SectionId section_id,
    bool expanded) {
  organizer::SetSectionExpanded(GetPrefs(), section_id, expanded);
}

void OrganizerPanelPageHandler::SetSectionShowAll(
    organizer_panel::mojom::SectionId section_id,
    bool show_all) {
  organizer::SetSectionShowAll(GetPrefs(), section_id, show_all);
}

void OrganizerPanelPageHandler::RecordTimeToAction(
    organizer_panel::mojom::Action action,
    bool is_filtered) {
  BrowserWindowInterface* const browser =
      webui::GetBrowserWindowInterface(web_contents_);
  if (!browser) {
    return;
  }
  auto* const controller = OrganizerPanelController::From(browser);
  if (!controller) {
    return;
  }
  const std::optional<base::TimeDelta> elapsed =
      controller->GetDisplayedDuration();
  if (!elapsed.has_value()) {
    return;
  }
  base::UmaHistogramMediumTimes(
      base::StrCat({"Tabs.Organizer.WebUI.TimeTo", ActionToString(action), "In",
                    is_filtered ? "Filtered" : "Unfiltered", "List"}),
      *elapsed);
}

void OrganizerPanelPageHandler::OnBrowserWindowInterfaceChanged() {
  organizer_panel_subscription_ = {};
  auto* browser = webui::GetBrowserWindowInterface(web_contents_);
  if (!browser) {
    return;
  }
  if (auto* panel_controller = OrganizerPanelController::From(browser)) {
    UpdateInTrayView(panel_controller);
    organizer_panel_subscription_ = panel_controller->RegisterOnStateChanged(
        base::BindRepeating(&OrganizerPanelPageHandler::UpdateInTrayView,
                            base::Unretained(this)));
  }
}

void OrganizerPanelPageHandler::UpdateInTrayView(
    OrganizerPanelController* controller) {
  CHECK(controller);
  const auto location = controller->GetCurrentOrganizerPanelLocation();
  if (location == OrganizerPanelLocation::kNone) {
    return;
  }
  const bool in_tray = location == OrganizerPanelLocation::kOrganizerTray;
  if (!in_tray_view_.has_value() || *in_tray_view_ != in_tray) {
    in_tray_view_ = in_tray;
    page_->OnIsInTrayViewChanged(in_tray);
  }
}

void OrganizerPanelPageHandler::OnSectionsStateChanged() {
  page_->OnSectionsStateChanged(
      base::MakeFlatMap<organizer_panel::mojom::SectionId,
                        organizer_panel::mojom::SectionStatePtr>(
          organizer::GetAllSectionStates(GetPrefs()), {},
          [](const organizer::SectionStateEntry& entry) {
            return std::make_pair(
                entry.section_id,
                organizer_panel::mojom::SectionState::New(
                    entry.state.expanded, entry.state.show_all));
          }));
}

PrefService& OrganizerPanelPageHandler::GetPrefs() const {
  PrefService* const prefs = profile_->GetPrefs();
  CHECK(prefs);
  return *prefs;
}
