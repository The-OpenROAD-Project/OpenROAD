// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "web/web.h"

#include <fcntl.h>
#include <netinet/in.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "boost/asio/any_io_executor.hpp"
#include "boost/asio/dispatch.hpp"
#include "boost/asio/io_context.hpp"
#include "boost/asio/ip/tcp.hpp"
#include "boost/asio/steady_timer.hpp"
#include "boost/asio/strand.hpp"
#include "boost/beast/core.hpp"
#include "boost/beast/http.hpp"
#include "boost/beast/websocket.hpp"
#include "boost/json/array.hpp"
#include "boost/json/object.hpp"
#include "boost/json/parse.hpp"
#include "boost/json/serialize.hpp"
#include "boost/json/value.hpp"
#include "clock_tree_report.h"
#include "color.h"
#include "fsv_handler.h"
#include "group_report.h"
#include "hierarchy_report.h"
#include "image_overlays.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbChipCallBackObj.h"
#include "renderer_controls.h"
#include "report_html.h"
#include "request_dispatcher.h"
#include "request_handler.h"
#include "script_view.h"
#include "tcl.h"
#include "tile_generator.h"
#include "timing_report.h"
#include "utl/CsvParser.h"
#include "utl/Logger.h"
#include "web/core.h"
#include "web/heatMap.h"
#include "web_assets.h"
#include "web_chart.h"
#include "web_gif.h"
#include "web_viewer_hook.h"

namespace web {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using Tcp = net::ip::tcp;

//------------------------------------------------------------------------------
//------------------------------------------------------------------------------

// Serialize a WebSocketResponse into the binary wire format:
//   [0..3] uint32_t id (big-endian)
//   [4]    uint8_t  type
//   [5..7] reserved
//   [8..]  payload
static std::vector<unsigned char> serialize_response(
    const WebSocketResponse& resp)
{
  std::vector<unsigned char> frame(8 + resp.payload.size());
  const uint32_t id_be = htonl(resp.id);
  std::memcpy(frame.data(), &id_be, 4);
  frame[4] = resp.type;
  frame[5] = frame[6] = frame[7] = 0;
  if (!resp.payload.empty()) {
    std::memcpy(frame.data() + 8, resp.payload.data(), resp.payload.size());
  }
  return frame;
}

//------------------------------------------------------------------------------
// HTTP request handler (serves embedded static assets + image downloads)
//------------------------------------------------------------------------------

namespace {

// The scheme every 401 names, so the viewer can tell this server's refusal of
// its token from a proxy's.
constexpr std::string_view kTokenChallenge = "OpenROAD-Token";

// Sanitize a client-supplied download filename before it goes into the
// Content-Disposition header: drop directory components, keep only
// [A-Za-z0-9._-] (replacing the rest with '_'), cap the length, and fall back
// to a default when empty.  Prevents header injection via quotes/CRLF.
std::string sanitizeFilename(std::string name)
{
  const auto slash = name.find_last_of("/\\");
  if (slash != std::string::npos) {
    name.erase(0, slash + 1);
  }
  constexpr std::size_t kMaxLen = 128;
  if (name.size() > kMaxLen) {
    name.resize(kMaxLen);
  }
  for (char& c : name) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9') || c == '.' || c == '_'
                    || c == '-';
    if (!ok) {
      c = '_';
    }
  }
  if (name.empty()) {
    name = "layout.png";
  }
  return name;
}

// "rrggbb", with or without a leading '#', to an opaque Color.  False for
// anything else: the /image query parameter writes it bare, the viewer's
// or_bg_color cookie carries the '#'.
bool parseHexColor(std::string_view s, Color& out)
{
  if (!s.empty() && s.front() == '#') {
    s.remove_prefix(1);
  }
  unsigned rgb = 0;
  if (s.size() != 6 || !parseIntExact(s, rgb, 16)) {
    return false;
  }
  out = Color{
      .r = static_cast<unsigned char>((rgb >> 16) & 0xFF),
      .g = static_cast<unsigned char>((rgb >> 8) & 0xFF),
      .b = static_cast<unsigned char>(rgb & 0xFF),
      .a = 255,
  };
  return true;
}

// Parse "x0,y0,x1,y1" (DBU) into a Rect.  Returns false on malformed input.
bool parseBbox(const std::string& s, odb::Rect& out)
{
  const std::string_view sv(s);
  int v[4];
  int idx = 0;
  std::size_t start = 0;
  while (idx < 4) {
    const std::size_t comma = sv.find(',', start);
    const std::string_view tok
        = sv.substr(start,
                    comma == std::string_view::npos ? std::string_view::npos
                                                    : comma - start);
    if (!parseIntExact(tok, v[idx++])) {
      return false;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }
  if (idx != 4) {
    return false;
  }
  out = odb::Rect(std::min(v[0], v[2]),
                  std::min(v[1], v[3]),
                  std::max(v[0], v[2]),
                  std::max(v[1], v[3]));
  return true;
}

// The plain-text response every HTTP answer to `req` starts from, security
// headers included.
http::response<http::string_body> textResponse(
    const http::status status,
    const http::request<http::string_body>& req,
    const bool keep_alive)
{
  http::response<http::string_body> res{status, req.version()};
  res.set(http::field::server, "OpenROAD");
  res.set(http::field::content_type, "text/plain");
  res.set(http::field::content_security_policy,
          contentSecurityPolicy(req[http::field::host]));
  res.set(http::field::x_content_type_options, "nosniff");
  res.set(http::field::x_frame_options, "DENY");
  res.set(http::field::referrer_policy, "no-referrer");
  res.keep_alive(keep_alive);
  return res;
}

// Render the layout image requested by /download/image into `res`.
void handleImageDownload(const std::shared_ptr<TileGenerator>& generator,
                         const std::map<std::string, std::string>& params,
                         utl::Logger* logger,
                         http::response<http::string_body>& res)
{
  if (!generator || !generator->getBlock()) {
    res.result(http::status::not_found);
    res.body() = "No design loaded.";
    return;
  }
  const auto type_it = params.find("type");
  const std::string type = type_it == params.end() ? "entire" : type_it->second;

  odb::Rect region;  // zero-area => entire die (renderImagePng default)
  if (type == "visible") {
    const auto bbox_it = params.find("bbox");
    if (bbox_it == params.end() || !parseBbox(bbox_it->second, region)) {
      res.result(http::status::bad_request);
      res.body() = "Missing or malformed bbox.";
      return;
    }
  }

  // Respect the session's layer visibility: the frontend sends the same
  // visibility payload it uses for tiles as a JSON `vis` query param.
  TileVisibility vis;
  const auto vis_it = params.find("vis");
  if (vis_it != params.end()) {
    // A malformed or wrongly typed vis falls back to defaults (all visible).
    try {
      vis.parseFromJson(boost::json::parse(vis_it->second).as_object());
    } catch (const std::exception& e) {
      debugPrint(logger, utl::WEB, "http", 1, "ignoring vis: {}", e.what());
    }
  }

  // Background color (RRGGBB hex) so the saved image matches the viewer's
  // background; absent or malformed => transparent.
  Color bg{};  // {0,0,0,0}
  const auto bg_it = params.find("bg");
  if (bg_it != params.end()) {
    parseHexColor(bg_it->second, bg);
  }

  const std::vector<unsigned char> png = generator->renderImagePng(
      region, /*width_px=*/0, /*dbu_per_pixel=*/0, vis, bg);

  const auto fname_it = params.find("filename");
  const std::string filename = sanitizeFilename(
      fname_it == params.end() ? "layout.png" : fname_it->second);
  res.set(http::field::content_type, "image/png");
  res.set(http::field::content_disposition,
          "attachment; filename=\"" + filename + "\"");
  res.body().assign(reinterpret_cast<const char*>(png.data()), png.size());
}

}  // namespace

// Holds the script gate (see ScriptGate) for its lifetime; check entered().
// Only `wait` blocks while the gate is closed, which the io threads must not.
class ScriptGateScope
{
 public:
  explicit ScriptGateScope(ScriptGate& gate, bool wait = false)
      : gate_(gate), entered_(wait ? gate.enter() : gate.tryEnter())
  {
  }
  ~ScriptGateScope()
  {
    if (entered_) {
      gate_.leave();
    }
  }
  ScriptGateScope(const ScriptGateScope&) = delete;
  ScriptGateScope& operator=(const ScriptGateScope&) = delete;
  bool entered() const { return entered_; }

 private:
  ScriptGate& gate_;
  const bool entered_;
};

// The routing itself.  Anything it throws is caught by handle_request below.
static http::response<http::string_body> dispatch_request(
    const http::request<http::string_body>& req,
    const std::shared_ptr<TileGenerator>& generator,
    ScriptGate& script_gate,
    const std::shared_ptr<SessionAuth>& auth,
    utl::Logger* logger)
{
  auto res = textResponse(http::status::ok, req, req.keep_alive());

  if (req.method() == http::verb::get) {
    // The route match uses the path alone; the query carries the token, the
    // ticket and the download's options.
    const std::string target(req.target());
    const std::string file_path = assetPathFromTarget(target);

    // Deny by default: only the embedded assets other than the page, which it
    // fetches without a query, are ungated; a new route cannot be left open.
    const auto* asset = findEmbeddedAsset(file_path);
    const bool needs_token = asset == nullptr || file_path == "/index.html";
    const auto params = parseQuery(target);

    // The launch ticket buys one redirect to the token, and only for the page:
    // the WebSocket and the download are reached after it, with the token.
    TicketUse ticket_use = TicketUse::kRefused;
    if (file_path == "/index.html") {
      const auto ticket = params.find("ticket");
      if (ticket != params.end()) {
        ticket_use = auth->redeemTicket(ticket->second);
      }
      if (ticket_use == TicketUse::kRedeemed) {
        res.result(http::status::found);
        res.set(http::field::location,
                authRedirectTarget(target, auth->token()));
        res.set(http::field::cache_control, "no-store");
        res.body() = "Redirecting to the viewer.";
        res.prepare_payload();
        return res;
      }
      if (ticket_use == TicketUse::kReused) {
        if (auth->firstReuse()) {
          logger->warn(utl::WEB,
                       129,
                       "Refused a launch ticket that was already used. If the "
                       "viewer did not open in your browser, another client "
                       "got there first: restart the server to revoke its "
                       "access.");
        } else {
          debugPrint(logger,
                     utl::WEB,
                     "auth",
                     1,
                     "Refused a launch ticket that was already used.");
        }
      }
    }

    if (needs_token && !tokenAllowed(params, auth->token())) {
      res.result(http::status::unauthorized);
      res.set(http::field::www_authenticate, kTokenChallenge);
      res.body() = ticket_use == TicketUse::kReused
                       ? "Unauthorized: this launch link was already used; "
                         "see the OpenROAD log."
                       : "Unauthorized: this viewer requires the access token "
                         "printed by OpenROAD when the server started.";
      res.prepare_payload();
      return res;
    }

    if (file_path == "/download/image") {
      const ScriptGateScope gate(script_gate);
      if (gate.entered()) {
        handleImageDownload(generator, params, logger, res);
      } else {
        res.result(http::status::service_unavailable);
        res.body() = kScriptBusyMsg;
      }
    } else {
      if (asset) {
        serveEmbeddedAsset(*asset, req[http::field::accept_encoding], res);
      } else {
        res.result(http::status::not_found);
        res.body() = "Resource not found.";
      }
    }
  } else {
    res.result(http::status::not_found);
    res.body() = "Resource not found.";
  }

  res.prepare_payload();
  return res;
}

// utl::Logger::error throws: answer 500 rather than drop the connection.
static http::response<http::string_body> handle_request(
    http::request<http::string_body>&& req,
    const std::shared_ptr<TileGenerator>& generator,
    ScriptGate& script_gate,
    const std::shared_ptr<SessionAuth>& auth,
    utl::Logger* logger)
{
  try {
    return dispatch_request(req, generator, script_gate, auth, logger);
  } catch (const std::exception& e) {
    logger->warn(utl::WEB, 126, "Request failed: {}", e.what());
    auto res = textResponse(
        http::status::internal_server_error, req, req.keep_alive());
    res.body() = "Request failed.";
    res.prepare_payload();
    return res;
  }
}

//------------------------------------------------------------------------------
// Connection count - caps the connections open at once
//------------------------------------------------------------------------------

namespace {

class ConnectionCount : public std::enable_shared_from_this<ConnectionCount>
{
 public:
  // One open connection; the session that owns it gives the place back.
  class Slot
  {
   public:
    explicit Slot(std::shared_ptr<ConnectionCount> count)
        : count_(std::move(count))
    {
    }
    ~Slot() { --count_->open_; }
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

   private:
    std::shared_ptr<ConnectionCount> count_;
  };

  explicit ConnectionCount(const int max) : max_(max) {}

  // Null when max connections are already open.
  std::unique_ptr<Slot> tryAcquire()
  {
    if (open_.fetch_add(1) >= max_) {
      --open_;
      return nullptr;
    }
    return std::make_unique<Slot>(shared_from_this());
  }

 private:
  const int max_;
  std::atomic<int> open_{0};
};

}  // namespace

//------------------------------------------------------------------------------
// WebSocket session - multiplexes many requests over a single connection
//------------------------------------------------------------------------------

class WebSocketSession : public std::enable_shared_from_this<WebSocketSession>,
                         public odb::dbChipCallBackObj,
                         public odb::dbBlockCallBackObj
{
  websocket::stream<beast::tcp_stream> websocket_;
  beast::flat_buffer buffer_;
  utl::Logger* logger_;

  // Handler objects (transport-independent, testable)
  SessionState state_;
  SelectHandler select_handler_;
  TclHandler tcl_handler_;
  TimingHandler timing_handler_;
  ClockTreeHandler clock_tree_handler_;
  TileHandler tile_handler_;
  DRCHandler drc_handler_;
  EditHandler edit_handler_;
  FieldSolverHandler fsv_handler_;

  // Registration-based request dispatcher (replaces parse/dispatch switches)
  RequestDispatcher dispatcher_;

  // The stream's executor is this connection's strand, which serializes the
  // reads, the writes, and this queue; one async_write runs at a time.
  struct PendingWrite
  {
    std::vector<unsigned char> frame;
    std::function<void()> on_complete;
  };
  std::deque<PendingWrite> write_queue_;
  bool writing_ = false;
  // Set by a failed write; later frames are dropped as they arrive.
  bool write_failed_ = false;

  // Runs the posted request handlers, in parallel, off the strand.
  net::any_io_executor handler_executor_;

  // Background search index initialization
  std::shared_ptr<TileGenerator> generator_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::thread init_thread_;

  // Debug-graphics hook (nullable).  When set, this session registers a
  // send callback for server-push broadcasts (pause/continue notifications).
  WebViewerHook* viewer_hook_ = nullptr;
  std::shared_ptr<SessionRegistry> registry_;  // the one viewer_token_ is in
  std::size_t viewer_token_ = 0;

  // In-flight request window announced to the client on connect.
  int max_in_flight_ = 16;

  std::unique_ptr<ConnectionCount::Slot> slot_;

 public:
  WebSocketSession(Tcp::socket&& socket,
                   net::any_io_executor handler_executor,
                   std::shared_ptr<TileGenerator> generator,
                   std::shared_ptr<TclEvaluator> tcl_eval,
                   std::shared_ptr<TimingReport> timing_report,
                   std::shared_ptr<ClockTreeReport> clock_report,
                   utl::Logger* logger,
                   WebViewerHook* viewer_hook,
                   int max_in_flight,
                   std::unique_ptr<ConnectionCount::Slot> slot,
                   fsv::FieldSolver* field_solver = nullptr);
  ~WebSocketSession();

  // Must run on the socket's strand, like every later operation.
  void run(http::request<http::string_body>&& req);

 private:
  void on_accept(beast::error_code ec);
  void do_read();
  void on_read(beast::error_code ec);
  void queue_response(const WebSocketResponse& resp,
                      std::function<void()> on_complete = {});
  void do_write();
  // Closes the socket, leaves the registry, and completes every queued write,
  // so no broadcastAndWait() fence waits on a dead stream.
  void failWrites(beast::error_code ec);
  // Stops the server pushes; a handler still running keeps the session alive,
  // and it must not count as a client meanwhile.  Idempotent.
  void unregisterSession();

  void inDbMarkerCategoryCreate(odb::dbMarkerCategory*) override
  {
    WebSocketResponse resp;
    resp.type = WebSocketResponse::kJson;
    const std::string json = R"({"type":"drcUpdated"})";
    resp.payload.assign(json.begin(), json.end());
    queue_response(resp);
  }

  void inDbMarkerCategoryDestroy(odb::dbMarkerCategory*) override
  {
    WebSocketResponse resp;
    resp.type = WebSocketResponse::kJson;
    const std::string json = R"({"type":"drcUpdated"})";
    resp.payload.assign(json.begin(), json.end());
    queue_response(resp);
  }

  void inDbMarkerCreate(odb::dbMarker*) override
  {
    WebSocketResponse resp;
    resp.type = WebSocketResponse::kJson;
    const std::string json = R"({"type":"drcUpdated"})";
    resp.payload.assign(json.begin(), json.end());
    queue_response(resp);
  }

  void inDbMarkerDestroy(odb::dbMarker*) override
  {
    WebSocketResponse resp;
    resp.type = WebSocketResponse::kJson;
    const std::string json = R"({"type":"drcUpdated"})";
    resp.payload.assign(json.begin(), json.end());
    queue_response(resp);
  }

  // Destroying any selectable object (via trigger_action or a Tcl
  // command) leaves the session's stored web::Selected wrappers holding
  // dangling odb pointers.  Raise the staleness flag — handlers drop the
  // whole selection state via consumeStaleSelection() before the next
  // dereference — and tell the client once so it clears its inspector.
  // Deliberately coarse: destroys are rare interactive events and
  // membership testing against indirect references (e.g. an ITerm of a
  // destroyed inst) is error-prone.
  void invalidateSelection()
  {
    if (state_.selection_stale.exchange(true)) {
      return;  // already pending (debounces mass deletes)
    }
    WebSocketResponse resp;
    resp.type = WebSocketResponse::kJson;
    const std::string json = R"({"type":"selection_invalidated"})";
    resp.payload.assign(json.begin(), json.end());
    queue_response(resp);
  }

  // Moving an object does not dangle any pointer, so the selection stands --
  // but every shape derived from the old placement is now wrong.  This fires
  // in all sessions, which is what makes another client's set_property edit
  // reach this one's cached highlight-group rectangles.
  void inDbPostMoveInst(odb::dbInst*) override
  {
    state_.highlight_geometry_stale = true;
  }
  void inDbInstSwapMasterAfter(odb::dbInst*) override
  {
    state_.highlight_geometry_stale = true;
  }

 public:
  void inDbInstDestroy(odb::dbInst*) override { invalidateSelection(); }
  void inDbNetDestroy(odb::dbNet*) override { invalidateSelection(); }
  // Rebuilds the block in place without a destroy callback per object.
  void inDbBlockClearBefore(odb::dbBlock*) override { invalidateSelection(); }
  void inDbITermDestroy(odb::dbITerm*) override { invalidateSelection(); }
  void inDbBTermDestroy(odb::dbBTerm*) override { invalidateSelection(); }
  void inDbBlockageDestroy(odb::dbBlockage*) override { invalidateSelection(); }
  void inDbGroupDestroy(odb::dbGroup*) override { invalidateSelection(); }
  void inDbObstructionDestroy(odb::dbObstruction*) override
  {
    invalidateSelection();
  }
};

// True when `name` is a registered heat map source's display name, which is
// what HeatMapRenderer uses for its single control.  A linear walk over the
// handful of registered sources: cheaper than building a set per request, and
// only reached for controls already known to be in the heat map group.
bool isRegisteredHeatMapName(const std::string& name)
{
  for (const web::HeatMapSourceHandle& source :
       web::getRegisteredHeatMapSources()) {
    if (source->getName() == name) {
      return true;
    }
  }
  return false;
}

void seedRendererControls(RendererControls& controls)
{
  for (web::Renderer* renderer : web::Gui::get()->renderers()) {
    // The controls a renderer declares are fixed once it has registered, so
    // one pass per renderer is enough — the render path calls this on every
    // tile and must not pay for the walk each time.
    if (!controls.markSeeded(renderer)) {
      continue;
    }
    for (const auto& [name, control] : renderer->getDisplayControls()) {
      controls.seed(renderer->displayControlPath(name), control.visibility);
    }
  }
}

void seedRendererControls(WebViewerHook* hook)
{
  if (hook == nullptr) {
    return;
  }
  seedRendererControls(hook->rendererControls());
}

// Serializes the per-renderer display controls for the `renderer_controls`
// request: {"type":"renderer_controls","controls":[...]}.  Flat list; the
// client groups by `group` the way registerRenderer merges renderers that
// share a group name.  `path` is what checkDisplayControl composes and what
// set_renderer_control takes, so the client never has to rebuild it.
//
// The heat maps are left out.  web::Gui::registerHeatMap gives every source a
// HeatMapRenderer whose single control gates its drawObjects, but the web
// draws heat maps through its own tile layer, driven by the dedicated
// "Heat Maps" group in the display-controls panel; serving these too put a
// second, settings-less "Heat Maps" group in the same panel.  They are still
// SEEDED here — that is what keeps them at their default of off, and so what
// stops the heat map from also being drawn through the renderer path, on top
// of the tile layer, whenever Debug Graphics is on.
std::string rendererControlsJson(WebViewerHook* hook)
{
  seedRendererControls(hook);

  // A control belongs to a heat map when BOTH its group and its name match:
  // the group literal mirrors HeatMapRenderer::getDisplayControlGroupName()
  // and the names come from the source registry (rather than
  // Gui::getHeatMaps, which the CLI-only gui library does not define).
  // Matching the name alone would silently drop an unrelated renderer's
  // control that happened to be called "Pin Density"; matching the group
  // alone would drop a real renderer that picked the same group name.

  boost::json::array controls;
  for (web::Renderer* renderer : web::Gui::get()->renderers()) {
    const std::string group = renderer->getDisplayControlGroupName();
    const bool heat_map_group = group == kHeatMapGroup;
    for (const auto& [name, control] : renderer->getDisplayControls()) {
      if (heat_map_group && isRegisteredHeatMapName(name)) {
        continue;
      }
      const std::string path = renderer->displayControlPath(name);
      boost::json::object o;
      o["group"] = group;
      o["name"] = name;
      o["path"] = path;
      o["visible"] = hook != nullptr ? hook->checkDisplayControlVisible(path)
                                     : control.visibility;
      // mutual_exclusivity is deliberately not serialized: the rule is
      // applied server-side by applyRendererControlExclusivity, and the
      // client re-reads the whole set after a change rather than predicting
      // which siblings moved.
      //
      // Qt binds interactive_setup to a double-click on the row; its only
      // user opens a Qt dialog (HeatMapRenderer::showSetup), which has no
      // meaning here, so it is deliberately not exposed either.
      controls.emplace_back(std::move(o));
    }
  }

  boost::json::object root;
  root["type"] = "renderer_controls";
  root["controls"] = std::move(controls);
  return boost::json::serialize(root);
}

void setRendererControl(RendererControls& controls,
                        const std::string& path,
                        const bool value)
{
  controls.set(path, value);
  if (value) {
    applyRendererControlExclusivity(controls, path);
  }
}

// The per-renderer control just switched on at `path` turns off the siblings
// it declares mutually exclusive with, mirroring
// DisplayControls::itemChanged: exclusivity is scoped to the parent group, an
// empty name means "every sibling", and renderers that share a group name
// share the parent, so a sibling can belong to another renderer.
void applyRendererControlExclusivity(RendererControls& controls,
                                     const std::string& path)
{
  std::string group;
  std::set<std::string> exclusivity;
  bool found = false;
  for (web::Renderer* renderer : web::Gui::get()->renderers()) {
    const std::string renderer_group = renderer->getDisplayControlGroupName();
    for (const auto& [name, control] : renderer->getDisplayControls()) {
      if (renderer->displayControlPath(name) == path) {
        group = renderer_group;
        exclusivity = control.mutual_exclusivity;
        found = true;
        break;
      }
    }
    if (found) {
      break;
    }
  }
  if (!found || exclusivity.empty()) {
    return;
  }
  const bool exclude_all = exclusivity.contains("");

  for (web::Renderer* renderer : web::Gui::get()->renderers()) {
    const std::string renderer_group = renderer->getDisplayControlGroupName();
    if (renderer_group != group) {
      continue;
    }
    for (const auto& [name, control] : renderer->getDisplayControls()) {
      if (!exclude_all && !exclusivity.contains(name)) {
        continue;
      }
      const std::string control_path = renderer->displayControlPath(name);
      if (control_path == path) {
        continue;
      }
      controls.set(control_path, false);
    }
  }
}

WebSocketSession::WebSocketSession(
    Tcp::socket&& socket,
    net::any_io_executor handler_executor,
    // NOLINTBEGIN(performance-unnecessary-value-param)
    std::shared_ptr<TileGenerator> generator,
    std::shared_ptr<TclEvaluator> tcl_eval,
    // NOLINTEND(performance-unnecessary-value-param)
    std::shared_ptr<TimingReport> timing_report,
    std::shared_ptr<ClockTreeReport> clock_report,
    utl::Logger* logger,
    WebViewerHook* viewer_hook,
    int max_in_flight,
    std::unique_ptr<ConnectionCount::Slot> slot,
    fsv::FieldSolver* field_solver)
    : websocket_(std::move(socket)),
      logger_(logger),
      select_handler_(generator, tcl_eval),
      tcl_handler_(tcl_eval),
      timing_handler_(generator, std::move(timing_report), tcl_eval),
      clock_tree_handler_(generator, std::move(clock_report), tcl_eval),
      tile_handler_(generator),
      drc_handler_(generator),
      edit_handler_(generator, tcl_eval),
      fsv_handler_(field_solver,
                   generator ? generator->getDb() : nullptr,
                   tcl_eval),
      handler_executor_(std::move(handler_executor)),
      generator_(std::move(generator)),
      tcl_eval_(std::move(tcl_eval)),
      viewer_hook_(viewer_hook),
      max_in_flight_(max_in_flight),
      slot_(std::move(slot))
{
  if (generator_) {
    odb::dbChip* chip = generator_->getChip();
    if (chip) {
      odb::dbChipCallBackObj::addOwner(chip);
      odb::dbBlock* block = chip->getBlock();
      if (block) {
        odb::dbBlockCallBackObj::addOwner(block);
      }
    }
  }

  // createHeatMapInstance() already leaves out built-ins the root chip has
  // no block for, so this can run unconditionally -- a chiplet heat map
  // registered before this session connects still needs to be picked up.
  tile_handler_.initializeHeatMaps(state_);

  // DB-mutating requests (set_property) notify every connected client so
  // all views re-render.  Fire-and-forget; safe from any thread.
  select_handler_.setBroadcastFn([hook = viewer_hook_](const std::string& j) {
    if (hook != nullptr) {
      hook->sessions().broadcast(j);
    }
  });

  // Labels are global, not per-session, so one client's edit changes what
  // every client should be drawing.
  tile_handler_.setBroadcastFn([hook = viewer_hook_](const std::string& j) {
    if (hook != nullptr) {
      hook->sessions().broadcast(j);
    }
  });

  // Register all handler request types with the dispatcher.
  select_handler_.registerRequests(dispatcher_);
  tcl_handler_.registerRequests(dispatcher_);
  timing_handler_.registerRequests(dispatcher_);
  clock_tree_handler_.registerRequests(dispatcher_);
  tile_handler_.registerRequests(dispatcher_);
  drc_handler_.registerRequests(dispatcher_);
  edit_handler_.registerRequests(dispatcher_);
  fsv_handler_.registerRequests(dispatcher_);

  // Free function handler
  dispatcher_.add("list_dir",
                  WebSocketRequest::kListDir,
                  [](const WebSocketRequest& req, SessionState&) {
                    return handleListDir(req);
                  });

  // Session-specific debug handlers (need viewer_hook_, run inline)
  dispatcher_.add(
      "debug_continue",
      WebSocketRequest::kDebugContinue,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        if (viewer_hook_ != nullptr) {
          viewer_hook_->continueExecution();
        }
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        const std::string json = R"({"ok":1})";
        resp.payload.assign(json.begin(), json.end());
        return resp;
      },
      /*run_inline=*/true);

  dispatcher_.add(
      "debug_charts",
      WebSocketRequest::kDebugCharts,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        boost::json::object root;
        boost::json::array charts;
        if (viewer_hook_ != nullptr) {
          const auto& hook_charts = viewer_hook_->charts();
          charts.reserve(hook_charts.size());
          for (WebChart* chart : hook_charts) {
            boost::json::object c;
            c["name"] = chart->name();
            c["x_label"] = chart->xLabel();
            boost::json::array y_labels;
            for (const auto& lbl : chart->yLabels()) {
              y_labels.emplace_back(lbl);
            }
            c["y_labels"] = std::move(y_labels);
            c["x_format"] = chart->xAxisFormat();
            boost::json::array y_formats;
            for (const auto& f : chart->yAxisFormats()) {
              y_formats.emplace_back(f);
            }
            c["y_formats"] = std::move(y_formats);
            boost::json::array points;
            const auto& chart_points = chart->points();
            points.reserve(chart_points.size());
            for (const auto& pt : chart_points) {
              boost::json::object p;
              p["x"] = pt.x;
              boost::json::array ys;
              ys.reserve(pt.ys.size());
              for (double v : pt.ys) {
                ys.emplace_back(v);
              }
              p["ys"] = std::move(ys);
              points.emplace_back(std::move(p));
            }
            c["points"] = std::move(points);
            charts.emplace_back(std::move(c));
          }
        }
        root["charts"] = std::move(charts);
        std::string s = boost::json::serialize(root);
        resp.payload.assign(s.begin(), s.end());
        return resp;
      },
      /*run_inline=*/true);

  // Client continuously syncs its full display-controls state here so the
  // Tcl save_display_controls command can persist it to a file.  Runs
  // inline (no net::post) — it only touches the mutex-guarded cache.
  dispatcher_.add(
      "set_display_state",
      WebSocketRequest::kSetDisplayState,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        if (viewer_hook_ != nullptr) {
          if (auto* state = req.json.if_contains("state")) {
            viewer_hook_->setDisplayState(boost::json::serialize(*state));
          }
        }
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        const std::string json = R"({"ok":1})";
        resp.payload.assign(json.begin(), json.end());
        return resp;
      },
      /*run_inline=*/true);

  // Serves the current custom-UI registry (Tcl-registered menu items /
  // toolbar buttons) to a client on connect.  Live updates arrive later as
  // {"type":"custom_ui",...} server-push broadcasts from WebViewerHook.
  dispatcher_.add(
      "custom_ui",
      WebSocketRequest::kCustomUi,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        const std::string json = viewer_hook_ != nullptr
                                     ? viewer_hook_->customUiJson()
                                     : R"({"type":"custom_ui","menu":[],)"
                                       R"("toolbar":[]})";
        resp.payload.assign(json.begin(), json.end());
        return resp;
      },
      /*run_inline=*/true);

  // Per-renderer display controls; see rendererControlsJson.
  dispatcher_.add(
      "renderer_controls",
      WebSocketRequest::kRendererControls,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        const std::string json = rendererControlsJson(viewer_hook_);
        resp.payload.assign(json.begin(), json.end());
        return resp;
      },
      /*run_inline=*/true);

  // Toggle one per-renderer control.  Mutual exclusivity is enforced here
  // rather than in the client, so the value the renderers read is right even
  // if a client sends only the row it changed.  Qt's rule
  // (DisplayControls::itemChanged): turning a control on unchecks the
  // siblings it names, within its own group; "" names every sibling.
  dispatcher_.add(
      "set_renderer_control",
      WebSocketRequest::kSetRendererControl,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        if (viewer_hook_ == nullptr) {
          return errorResponse(req.id, "server error: no viewer");
        }
        try {
          const std::string path = std::string(req.json.at("path").as_string());
          const bool value = req.json.at("value").as_bool();
          setRendererControl(viewer_hook_->rendererControls(), path, value);
          // Every client shows the same server-side state, so tell them all;
          // the renderers redraw from the new values on the next tile.
          viewer_hook_->sessions().broadcast(
              R"({"type":"renderer_controls_changed"})");
        } catch (const std::exception& e) {
          return errorResponse(req.id,
                               std::string("server error: ") + e.what());
        }
        const std::string json = R"({"ok":1})";
        resp.payload.assign(json.begin(), json.end());
        return resp;
      },
      /*run_inline=*/true);

  // Options > "Show polygon decomposition" (2.15).  With no "value" this is
  // the getter a connecting client uses to sync its menu; with one it sets
  // the flag.  The setting is server-global, matching the single Qt window,
  // so a change is broadcast and every client re-requests its overlay — the
  // overlay handler notices the flip and re-derives the highlight shapes.
  dispatcher_.add(
      "poly_decomp",
      WebSocketRequest::kPolyDecomp,
      [this](const WebSocketRequest& req, SessionState&) -> WebSocketResponse {
        WebSocketResponse resp;
        resp.id = req.id;
        resp.type = WebSocketResponse::kJson;
        auto* gui = web::Gui::get();
        const auto* value = req.json.if_contains("value");
        if (value != nullptr && value->is_bool()) {
          const bool requested = value->get_bool();
          if (requested != gui->usePolyDecompView()) {
            gui->setUsePolyDecompView(requested);
            if (viewer_hook_ != nullptr) {
              viewer_hook_->sessions().broadcast(
                  std::string(R"({"type":"poly_decomp","value":)")
                  + (requested ? "true" : "false") + "}");
            }
          }
        }
        const std::string json = std::string(R"({"value":)")
                                 + (gui->usePolyDecompView() ? "true" : "false")
                                 + "}";
        resp.payload.assign(json.begin(), json.end());
        return resp;
      },
      /*run_inline=*/true);
}

WebSocketSession::~WebSocketSession()
{
  if (generator_) {
    odb::dbChip* chip = generator_->getChip();
    if (chip) {
      odb::dbChipCallBackObj::removeOwner();
      odb::dbBlock* block = chip->getBlock();
      if (block) {
        odb::dbBlockCallBackObj::removeOwner();
      }
    }
  }
  unregisterSession();
  // The init thread may have dropped the last reference, and then this runs on
  // it, where a join would deadlock.
  joinUnlessSelf(init_thread_);
  std::lock_guard<std::mutex> lock(state_.heatmap_mutex);
  if (!state_.active_heatmap.empty()) {
    auto active = state_.heatmaps.find(state_.active_heatmap);
    if (active != state_.heatmaps.end()) {
      active->second->onHide();
    }
  }
}

void WebSocketSession::run(http::request<http::string_body>&& req)
{
  // Tile responses are mostly small and arrive in bursts — a viewport is one
  // request per layer per grid square, and the empty ones carry no payload at
  // all.  Nagle holds a small segment until the previous one is acknowledged,
  // so the first reply of a burst waits on the client's delayed ACK and the
  // whole burst stalls behind it.  Measured over loopback: a viewport served
  // entirely from the tile cache took 1274 ms with Nagle on and 19.9 ms with it
  // off, and a cold one 2157 ms against 1732 ms.
  //
  // Failing to set it is not worth refusing the connection over: the session
  // still works, just with the stall.
  beast::error_code nodelay_ec;
  beast::get_lowest_layer(websocket_)
      .socket()
      .set_option(net::ip::tcp::no_delay(true), nodelay_ec);
  if (nodelay_ec) {
    debugPrint(logger_,
               utl::WEB,
               "websocket",
               1,
               "could not disable Nagle on the tile socket: {}",
               nodelay_ec.message());
  }

  websocket_.set_option(
      websocket::stream_base::timeout::suggested(beast::role_type::server));
  websocket_.set_option(
      websocket::stream_base::decorator([](websocket::response_type& res) {
        res.set(http::field::server, "OpenROAD WebSocket Server");
      }));

  websocket_.async_accept(req,
                          [self = shared_from_this()](beast::error_code ec) {
                            self->on_accept(ec);
                          });
}

void WebSocketSession::on_accept(beast::error_code ec)
{
  if (ec) {
    debugPrint(logger_,
               utl::WEB,
               "websocket",
               1,
               "websocket accept error: {}",
               ec.message());
    return;
  }

  // Register this session with the viewer hook so debug_paused /
  // debug_refresh / debug_resumed push messages reach the client.  The
  // lambda captures a weak_ptr so we never keep the session alive on the
  // registry's behalf.  This must happen AFTER accept completes — writing
  // before the handshake finishes sends masked (client-role) frames that
  // browsers reject with "A server must not mask any frames".
  if (viewer_hook_ != nullptr) {
    auto weak_self = std::weak_ptr<WebSocketSession>(shared_from_this());
    registry_ = viewer_hook_->sessionsHandle();
    viewer_token_ = registry_->add(
        // SendFn — queue a JSON push message on this session's write queue.
        [weak_self](const std::string& json) {
          auto self = weak_self.lock();
          if (!self) {
            return;
          }
          WebSocketResponse resp;
          resp.id = 0;
          resp.type = WebSocketResponse::kJson;
          resp.payload.assign(json.begin(), json.end());
          self->queue_response(resp);
        },
        // SendAndWaitFn — queue a JSON push message and invoke the callback
        // after async_write completes.
        [weak_self](const std::string& json, std::function<void()> fn) {
          auto self = weak_self.lock();
          if (!self) {
            fn();  // session gone — signal fence immediately
            return;
          }
          WebSocketResponse resp;
          resp.id = 0;
          resp.type = WebSocketResponse::kJson;
          resp.payload.assign(json.begin(), json.end());
          self->queue_response(resp, std::move(fn));
        });

    // Flush any log output that accumulated before this client
    // connected (splash screen, script output, etc.).
    viewer_hook_->drainLogs();

    // A client joining mid-pause (typically the browser a debug pause just
    // opened) missed the debug_paused broadcast; replay it so the client
    // shows Continue and fetches the debug charts.
    if (viewer_hook_->isPaused()) {
      WebSocketResponse paused;
      paused.id = 0;
      paused.type = WebSocketResponse::kJson;
      const std::string json = R"({"type":"debug_paused"})";
      paused.payload.assign(json.begin(), json.end());
      queue_response(paused);
    }

    // Tell a client joining while the script runs, so it waits for the
    // script_running push that ends the run rather than retrying.  Under the
    // gate's lock, so no change can be broadcast ahead of this message.
    tcl_eval_->script_gate.withState([this](bool closed) {
      if (closed) {
        WebSocketResponse running;
        running.id = 0;
        running.type = WebSocketResponse::kJson;
        const std::string json = scriptRunningJson(/*running=*/true);
        running.payload.assign(json.begin(), json.end());
        queue_response(running);
      }
    });
  }

  // Tell the client how many requests to keep in flight at once. This bounds
  // the client's send rate so a burst of tile requests (rapid pan/zoom) can't
  // flood the socket send buffer and wedge the connection. The limit is scaled
  // to the server's I/O worker count (see WebServer::serve). Sent first so the
  // client has it before requesting any tiles.
  {
    WebSocketResponse cfg;
    cfg.id = 0;
    cfg.type = WebSocketResponse::kJson;
    const std::string cfg_json = R"({"type":"config","max_in_flight":)"
                                 + std::to_string(max_in_flight_) + "}";
    cfg.payload.assign(cfg_json.begin(), cfg_json.end());
    queue_response(cfg);
  }

  // Build search indices in the background; tiles render without shapes
  // until ready, then a "refresh" push notification triggers a redraw.
  init_thread_ = std::thread([self = shared_from_this()]() {
    {
      const ScriptGateScope gate(self->tcl_eval_->script_gate, /*wait=*/true);
      if (!gate.entered()) {
        return;
      }
      self->generator_->eagerInit();
    }
    // Only send refresh if there's actually a design to render.
    // Without this guard, eagerInit returns instantly when no block is
    // loaded and the push races with async_accept (Beast soft_mutex crash).
    // We gate on the dbChip (not dbBlock) so 3DBlox multi-tech designs
    // — whose top chip is HIER and has no dbBlock — still register the
    // chip observer and send the refresh notification.
    if (!self->generator_->getChip()) {
      return;
    }

    // Re-register chip/block observer if the chip was created after session
    // construction (e.g. read_def ran after browser connected).
    if (!self->odb::dbChipCallBackObj::hasOwner()) {
      odb::dbChip* chip = self->generator_->getChip();
      if (chip) {
        self->odb::dbChipCallBackObj::addOwner(chip);
        odb::dbBlock* block = chip->getBlock();
        if (block && !self->odb::dbBlockCallBackObj::hasOwner()) {
          self->odb::dbBlockCallBackObj::addOwner(block);
        }
      }
    }

    // Send server-push refresh notification (id=0)
    WebSocketResponse resp;
    resp.id = 0;
    resp.type = WebSocketResponse::kJson;
    const std::string json = R"({"type":"refresh"})";
    resp.payload.assign(json.begin(), json.end());
    self->queue_response(resp);
  });

  do_read();
}

void WebSocketSession::do_read()
{
  websocket_.async_read(
      buffer_, [self = shared_from_this()](beast::error_code ec, std::size_t) {
        self->on_read(ec);
      });
}

namespace {

// Run a request handler, converting any exception into an error response.
//
// An exception escaping a handler reaches runIoContext(), which logs it, but
// the request goes unanswered and, on the read thread, the session stops
// reading.  A malformed request must cost the client one error response,
// never the session.
//
// The obvious offender is a field whose JSON type is wrong -- boost::json's
// as_int64()/as_string() throw rather than return an error.  See
// parseTileCoords() in request_handler.h for why a careful client cannot avoid
// this on its own.
WebSocketResponse invoke_handler(const RequestDispatcher::HandleFn& handle,
                                 const WebSocketRequest& req,
                                 SessionState& state)
{
  WebSocketResponse resp;
  // `handle` returns by value, so on a throw `resp` is still the untouched
  // default -- no partial payload to clear.
  try {
    resp = handle(req, state);
  } catch (const std::exception& e) {
    resp = errorResponse(req.id, std::string("server error: ") + e.what());
  }
  resp.request_type = req.raw_type;
  return resp;
}

}  // namespace

void WebSocketSession::on_read(beast::error_code ec)
{
  if (ec) {
    if (ec != websocket::error::closed) {
      debugPrint(logger_,
                 utl::WEB,
                 "websocket",
                 1,
                 "websocket read error: {}",
                 ec.message());
    }
    unregisterSession();
    // The init thread or a posted handler can keep the session alive past its
    // connection, so give the descriptor and the place back now.
    beast::error_code ignored;
    beast::get_lowest_layer(websocket_).socket().close(ignored);
    slot_.reset();
    return;
  }

  const std::string msg = beast::buffers_to_string(buffer_.data());
  buffer_.consume(buffer_.size());

  WebSocketRequest req = dispatcher_.parse(msg);
  auto self = shared_from_this();

  const auto* entry = dispatcher_.find(req.type);
  if (entry != nullptr) {
    if (entry->run_inline) {
      queue_response(invoke_handler(entry->handle, req, state_));
    } else {
      auto handle = entry->handle;
      net::post(
          handler_executor_,
          [self = std::move(self),
           req = std::move(req),
           handle = std::move(handle)]() {
            const ScriptGateScope gate(self->tcl_eval_->script_gate);
            if (!gate.entered()) {
              WebSocketResponse busy;
              busy.id = req.id;
              busy.type = WebSocketResponse::kError;
              busy.request_type = req.raw_type;
              const std::string_view msg = kScriptBusyMsg;
              busy.payload.assign(msg.begin(), msg.end());
              self->queue_response(busy);
              return;
            }
            self->queue_response(invoke_handler(handle, req, self->state_));
          });
    }
  } else {
    // Unknown type -- return an error so the client knows the request
    // was not understood (e.g. typo or client/server version mismatch).
    WebSocketResponse resp;
    resp.id = req.id;
    resp.type = WebSocketResponse::kError;
    resp.request_type = req.raw_type;
    std::string err;
    if (!req.raw_type.empty()) {
      err = "Unknown request type: " + req.raw_type;
    } else if (!req.parse_error.empty()) {
      err = "Malformed request: " + req.parse_error;
    } else {
      err = "Malformed request (missing or invalid id/type)";
    }
    resp.payload.assign(err.begin(), err.end());
    queue_response(resp);
  }

  do_read();
}

void WebSocketSession::queue_response(const WebSocketResponse& resp,
                                      std::function<void()> on_complete)
{
  // Surface every error response in the server log so contract violations
  // (malformed payloads, missing fields, wrong field types) are visible to
  // the operator/developer and not silently swallowed by the client.
  // A busy reply (see ScriptGate) is not one, and goes out per tile while a
  // script runs, so it is not logged.
  const std::string_view err(reinterpret_cast<const char*>(resp.payload.data()),
                             resp.payload.size());
  if (resp.type == WebSocketResponse::kError && err != kScriptBusyMsg) {
    const std::string type_label
        = resp.request_type.empty() ? "unknown" : resp.request_type;
    logger_->warn(utl::WEB,
                  43,
                  "request id={} type={} failed: {}",
                  resp.id,
                  type_label,
                  err);
  }

  std::vector<unsigned char> frame = serialize_response(resp);

  net::post(
      websocket_.get_executor(),
      [self = shared_from_this(),
       frame = std::move(frame),
       on_complete = std::move(on_complete)]() mutable {
        if (self->write_failed_) {
          // Nothing more reaches the client, but a fence must still clear.
          if (on_complete) {
            on_complete();
          }
          return;
        }
        self->write_queue_.push_back(PendingWrite{
            .frame = std::move(frame), .on_complete = std::move(on_complete)});
        if (!self->writing_) {
          self->do_write();
        }
      });
}

void WebSocketSession::do_write()
{
  if (write_queue_.empty()) {
    writing_ = false;
    return;
  }
  writing_ = true;
  websocket_.binary(true);
  websocket_.async_write(
      net::buffer(write_queue_.front().frame),
      [self = shared_from_this()](beast::error_code ec, std::size_t) {
        if (ec) {
          self->failWrites(ec);
          return;
        }
        auto on_complete = std::move(self->write_queue_.front().on_complete);
        self->write_queue_.pop_front();
        if (on_complete) {
          on_complete();
        }
        self->do_write();
      });
}

void WebSocketSession::failWrites(const beast::error_code ec)
{
  debugPrint(logger_,
             utl::WEB,
             "websocket",
             1,
             "websocket write error: {}",
             ec.message());
  write_failed_ = true;
  writing_ = false;
  unregisterSession();
  // Ends the pending read too, so the session goes and the client reconnects.
  beast::get_lowest_layer(websocket_).close();
  // Swapped out first: a callback may queue another frame.
  std::deque<PendingWrite> dropped = std::exchange(write_queue_, {});
  for (PendingWrite& write : dropped) {
    if (write.on_complete) {
      write.on_complete();
    }
  }
}

void WebSocketSession::unregisterSession()
{
  if (registry_ && viewer_token_ != 0) {
    registry_->remove(viewer_token_);
    viewer_token_ = 0;
  }
}

//------------------------------------------------------------------------------
// HTTP session - handles traditional HTTP connections
//------------------------------------------------------------------------------

class HttpSession : public std::enable_shared_from_this<HttpSession>
{
  beast::tcp_stream stream_;
  beast::flat_buffer buffer_;
  std::shared_ptr<http::response<http::string_body>> res_;
  std::unique_ptr<http::response_serializer<http::string_body>> serializer_;
  http::request<http::string_body> req_;
  std::shared_ptr<TileGenerator> generator_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  utl::Logger* logger_;
  std::shared_ptr<SessionAuth> auth_;
  ConnectionLimits limits_;
  std::unique_ptr<ConnectionCount::Slot> slot_;

 public:
  HttpSession(Tcp::socket&& socket,
              std::shared_ptr<TileGenerator> generator,
              std::shared_ptr<TclEvaluator> tcl_eval,
              utl::Logger* logger,
              std::shared_ptr<SessionAuth> auth,
              const ConnectionLimits& limits,
              std::unique_ptr<ConnectionCount::Slot> slot);

  void run() { do_read(); }

  void run_with_request(http::request<http::string_body> req,
                        beast::flat_buffer buffer);

 private:
  void do_read();
  void on_read(beast::error_code ec);
  void do_write();
  void on_write(beast::error_code ec);
  void do_close();
};

HttpSession::HttpSession(Tcp::socket&& socket,
                         std::shared_ptr<TileGenerator> generator,
                         std::shared_ptr<TclEvaluator> tcl_eval,
                         utl::Logger* logger,
                         std::shared_ptr<SessionAuth> auth,
                         const ConnectionLimits& limits,
                         std::unique_ptr<ConnectionCount::Slot> slot)
    : stream_(std::move(socket)),
      generator_(std::move(generator)),
      tcl_eval_(std::move(tcl_eval)),
      logger_(logger),
      auth_(std::move(auth)),
      limits_(limits),
      slot_(std::move(slot))
{
}

void HttpSession::run_with_request(http::request<http::string_body> req,
                                   beast::flat_buffer buffer)
{
  req_ = std::move(req);
  buffer_ = std::move(buffer);
  on_read({});
}

void HttpSession::do_read()
{
  req_ = {};
  // Also what an idle keep-alive connection gets before it is dropped.
  stream_.expires_after(limits_.request_timeout);
  http::async_read(
      stream_,
      buffer_,
      req_,
      [self = shared_from_this()](beast::error_code ec, std::size_t) {
        self->on_read(ec);
      });
}

void HttpSession::on_read(beast::error_code ec)
{
  if (ec == http::error::end_of_stream) {
    do_close();
    return;
  }
  if (ec) {
    debugPrint(
        logger_, utl::WEB, "http", 1, "http read error: {}", ec.message());
    return;
  }

  res_ = std::make_shared<http::response<http::string_body>>(handle_request(
      std::move(req_), generator_, tcl_eval_->script_gate, auth_, logger_));
  serializer_
      = std::make_unique<http::response_serializer<http::string_body>>(*res_);
  do_write();
}

void HttpSession::do_write()
{
  // Re-armed for each write, so a slow reader that keeps reading is not cut
  // off; one that stops is.
  stream_.expires_after(limits_.write_timeout);
  http::async_write_some(
      stream_,
      *serializer_,
      [self = shared_from_this()](beast::error_code ec, std::size_t) {
        if (!ec && !self->serializer_->is_done()) {
          self->do_write();
          return;
        }
        self->on_write(ec);
      });
}

void HttpSession::on_write(beast::error_code ec)
{
  if (ec) {
    debugPrint(
        logger_, utl::WEB, "http", 1, "http write error: {}", ec.message());
    return;
  }

  bool keep_alive = res_->keep_alive();
  serializer_.reset();
  res_ = nullptr;

  if (keep_alive) {
    do_read();
  } else {
    do_close();
  }
}

void HttpSession::do_close()
{
  beast::error_code ec;
  stream_.socket().shutdown(Tcp::socket::shutdown_send, ec);
}

//------------------------------------------------------------------------------
// Detect session - reads first HTTP request, routes to WS or HTTP session
//------------------------------------------------------------------------------

class DetectSession : public std::enable_shared_from_this<DetectSession>
{
  beast::tcp_stream stream_;
  // Handed on to the WebSocket session; see its handler_executor_.
  net::any_io_executor handler_executor_;
  beast::flat_buffer buffer_;
  std::shared_ptr<TileGenerator> generator_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::shared_ptr<TimingReport> timing_report_;
  std::shared_ptr<ClockTreeReport> clock_report_;
  http::request<http::string_body> req_;
  utl::Logger* logger_;
  WebViewerHook* viewer_hook_ = nullptr;
  int max_in_flight_ = 16;
  std::shared_ptr<SessionAuth> auth_;
  ConnectionLimits limits_;
  std::unique_ptr<ConnectionCount::Slot> slot_;
  fsv::FieldSolver* field_solver_ = nullptr;

 public:
  DetectSession(Tcp::socket&& socket,
                net::any_io_executor handler_executor,
                std::shared_ptr<TileGenerator> generator,
                std::shared_ptr<TclEvaluator> tcl_eval,
                std::shared_ptr<TimingReport> timing_report,
                std::shared_ptr<ClockTreeReport> clock_report,
                utl::Logger* logger,
                WebViewerHook* viewer_hook,
                int max_in_flight,
                std::shared_ptr<SessionAuth> auth,
                const ConnectionLimits& limits,
                std::unique_ptr<ConnectionCount::Slot> slot,
                fsv::FieldSolver* field_solver = nullptr);

  void run();

 private:
  void do_read();
  void on_read(beast::error_code ec);
  // Answer and close, for a handshake refused before the upgrade.
  void reject(http::status status, std::string_view body);
};

DetectSession::DetectSession(Tcp::socket&& socket,
                             net::any_io_executor handler_executor,
                             std::shared_ptr<TileGenerator> generator,
                             std::shared_ptr<TclEvaluator> tcl_eval,
                             std::shared_ptr<TimingReport> timing_report,
                             std::shared_ptr<ClockTreeReport> clock_report,
                             utl::Logger* logger,
                             WebViewerHook* viewer_hook,
                             int max_in_flight,
                             std::shared_ptr<SessionAuth> auth,
                             const ConnectionLimits& limits,
                             std::unique_ptr<ConnectionCount::Slot> slot,
                             fsv::FieldSolver* field_solver)
    : stream_(std::move(socket)),
      handler_executor_(std::move(handler_executor)),
      generator_(std::move(generator)),
      tcl_eval_(std::move(tcl_eval)),
      timing_report_(std::move(timing_report)),
      clock_report_(std::move(clock_report)),
      logger_(logger),
      viewer_hook_(viewer_hook),
      max_in_flight_(max_in_flight),
      auth_(std::move(auth)),
      limits_(limits),
      slot_(std::move(slot)),
      field_solver_(field_solver)
{
}

void DetectSession::reject(const http::status status,
                           const std::string_view body)
{
  auto res = std::make_shared<http::response<http::string_body>>(
      textResponse(status, req_, /*keep_alive=*/false));
  res->set(http::field::server, "OpenROAD WebSocket Server");
  if (status == http::status::unauthorized) {
    res->set(http::field::www_authenticate, kTokenChallenge);
  }
  res->body() = std::string(body);
  res->prepare_payload();
  // Keep `res` alive until the write completes, then shut the socket down
  // for a graceful FIN — same teardown as HttpSession::do_close.
  stream_.expires_after(limits_.write_timeout);
  http::async_write(
      stream_,
      *res,
      [self = shared_from_this(), res](beast::error_code, std::size_t) {
        beast::error_code ec;
        self->stream_.socket().shutdown(Tcp::socket::shutdown_send, ec);
      });
}

void DetectSession::run()
{
  // Start on the connection's strand, where every later operation runs.
  net::dispatch(stream_.get_executor(),
                [self = shared_from_this()] { self->do_read(); });
}

void DetectSession::do_read()
{
  // The token is only checked once the request is in, so this also bounds a
  // client that never sends one.
  stream_.expires_after(limits_.request_timeout);
  http::async_read(
      stream_,
      buffer_,
      req_,
      [self = shared_from_this()](beast::error_code ec, std::size_t) {
        self->on_read(ec);
      });
}

void DetectSession::on_read(beast::error_code ec)
{
  if (ec) {
    debugPrint(
        logger_, utl::WEB, "http", 1, "detect read error: {}", ec.message());
    return;
  }

  if (websocket::is_upgrade(req_)) {
    // Reject a cross-origin handshake before upgrading (issue #11167): the
    // WebSocket carries a full Tcl interpreter, and the same-origin policy does
    // not stop a foreign page a victim visits from opening the socket.  The
    // browser sets Origin and page JavaScript cannot forge it, so this gates
    // the browser cross-site vector.  It does NOT authenticate a non-browser
    // network client, which controls every header; the token below does.
    const std::string_view origin = req_[http::field::origin];
    const std::string_view host = req_[http::field::host];
    if (!webSocketOriginAllowed(origin, host)) {
      // The Origin is attacker-controlled; strip control characters and cap
      // the length so it cannot inject newlines/escape sequences into the log.
      const std::string_view clipped = origin.substr(0, 128);
      std::string safe_origin;
      safe_origin.reserve(clipped.size());
      for (const char c : clipped) {
        safe_origin.push_back(
            std::isprint(static_cast<unsigned char>(c)) != 0 ? c : '?');
      }
      logger_->warn(utl::WEB,
                    78,
                    "Rejected WebSocket upgrade from disallowed Origin \"{}\".",
                    safe_origin);
      reject(http::status::forbidden,
             "Forbidden: cross-origin WebSocket rejected.");
      return;
    }
    // Only the first refusal warns; repeats, such as a tab left from an old
    // session, are debug output.
    if (!requestTokenAllowed(req_.target(), auth_->token())) {
      if (auth_->firstRejection()) {
        logger_->warn(utl::WEB,
                      121,
                      "Rejected WebSocket upgrade with a missing or invalid "
                      "access token; further rejections: set_debug_level WEB "
                      "auth 1.");
      } else {
        debugPrint(logger_,
                   utl::WEB,
                   "auth",
                   1,
                   "Rejected WebSocket upgrade with a missing or invalid "
                   "access token.");
      }
      reject(http::status::unauthorized,
             "Unauthorized: missing or invalid access token.");
      return;
    }
    // WebSocket upgrade - hand off to WebSocketSession
    auto websocket_session
        = std::make_shared<WebSocketSession>(stream_.release_socket(),
                                             handler_executor_,
                                             generator_,
                                             tcl_eval_,
                                             timing_report_,
                                             clock_report_,
                                             logger_,
                                             viewer_hook_,
                                             max_in_flight_,
                                             std::move(slot_),
                                             field_solver_);
    websocket_session->run(std::move(req_));
  } else {
    // Regular HTTP - hand off to session with already-read request
    auto s = std::make_shared<HttpSession>(stream_.release_socket(),
                                           generator_,
                                           tcl_eval_,
                                           logger_,
                                           auth_,
                                           limits_,
                                           std::move(slot_));
    s->run_with_request(std::move(req_), std::move(buffer_));
  }
}

//------------------------------------------------------------------------------
// Listener - accepts incoming connections
//------------------------------------------------------------------------------

namespace {
// Without a free descriptor (EMFILE, ENFILE), accept fails again at once.
constexpr auto kAcceptRetryDelay = std::chrono::milliseconds(100);
}  // namespace

class Listener : public std::enable_shared_from_this<Listener>
{
  net::io_context& ioc_;
  Tcp::acceptor acceptor_;
  net::steady_timer retry_timer_;
  // Set while accepts fail, so the warning goes out once per episode.
  bool accept_failing_ = false;
  std::shared_ptr<TileGenerator> generator_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::shared_ptr<TimingReport> timing_report_;
  std::shared_ptr<ClockTreeReport> clock_report_;
  utl::Logger* logger_;
  WebViewerHook* viewer_hook_ = nullptr;
  int max_in_flight_ = 16;
  std::shared_ptr<SessionAuth> auth_;
  ConnectionLimits limits_;
  std::shared_ptr<ConnectionCount> connections_;
  std::atomic<bool> refusal_warned_ = false;
  fsv::FieldSolver* field_solver_ = nullptr;

 public:
  Listener(net::io_context& ioc,
           const Tcp::endpoint& endpoint,
           std::shared_ptr<TileGenerator> generator,
           std::shared_ptr<TclEvaluator> tcl_eval,
           std::shared_ptr<TimingReport> timing_report,
           std::shared_ptr<ClockTreeReport> clock_report,
           utl::Logger* logger,
           WebViewerHook* viewer_hook,
           int max_in_flight,
           std::shared_ptr<SessionAuth> auth,
           const ConnectionLimits& limits,
           fsv::FieldSolver* field_solver = nullptr);

  void run() { do_accept(); }

  // The actual port the acceptor bound to (useful when port 0 was
  // requested and the OS assigned a free port).
  uint16_t port() const { return acceptor_.local_endpoint().port(); }

  // Close the acceptor so its destructor doesn't touch a dying
  // io_context.  Called after the io threads are joined: the acceptor and
  // the retry timer belong to them.
  void close()
  {
    beast::error_code ec;
    acceptor_.close(ec);
    retry_timer_.cancel();
  }

 private:
  void do_accept();
  void on_accept(beast::error_code ec, Tcp::socket socket);
};

Listener::Listener(net::io_context& ioc,
                   const Tcp::endpoint& endpoint,
                   std::shared_ptr<TileGenerator> generator,
                   std::shared_ptr<TclEvaluator> tcl_eval,
                   std::shared_ptr<TimingReport> timing_report,
                   std::shared_ptr<ClockTreeReport> clock_report,
                   utl::Logger* logger,
                   WebViewerHook* viewer_hook,
                   int max_in_flight,
                   std::shared_ptr<SessionAuth> auth,
                   const ConnectionLimits& limits,
                   fsv::FieldSolver* field_solver)
    : ioc_(ioc),
      acceptor_(ioc),
      retry_timer_(ioc),
      generator_(std::move(generator)),
      tcl_eval_(std::move(tcl_eval)),
      timing_report_(std::move(timing_report)),
      clock_report_(std::move(clock_report)),
      logger_(logger),
      viewer_hook_(viewer_hook),
      max_in_flight_(max_in_flight),
      auth_(std::move(auth)),
      limits_(limits),
      connections_(std::make_shared<ConnectionCount>(limits.max_connections)),
      field_solver_(field_solver)
{
  beast::error_code ec;

  acceptor_.open(endpoint.protocol(), ec);
  if (ec) {
    logger_->error(utl::WEB, 10, "Failed to open acceptor: {}", ec.message());
  }
  // Not inherited by a browser or a Tcl `exec`, which would hold the port
  // after openroad exits.
  fcntl(acceptor_.native_handle(), F_SETFD, FD_CLOEXEC);

  acceptor_.set_option(net::socket_base::reuse_address(true), ec);
  if (ec) {
    logger_->error(
        utl::WEB, 11, "Failed to set reuse_address option: {}", ec.message());
  }

  acceptor_.bind(endpoint, ec);
  if (ec) {
    logger_->error(
        utl::WEB, 17, "Failed to bind to endpoint: {}", ec.message());
  }

  acceptor_.listen(net::socket_base::max_listen_connections, ec);
  if (ec) {
    logger_->error(utl::WEB, 18, "Failed to listen: {}", ec.message());
  }
}

void Listener::do_accept()
{
  // Beast runs a stream's internal operations, and its timer, on the
  // socket's executor, so each connection's socket gets its own strand.
  acceptor_.async_accept(
      net::make_strand(ioc_),
      [self = shared_from_this()](beast::error_code ec, Tcp::socket socket) {
        self->on_accept(ec, std::move(socket));
      });
}

void Listener::on_accept(beast::error_code ec, Tcp::socket socket)
{
  if (ec) {
    debugPrint(logger_, utl::WEB, "http", 1, "accept error: {}", ec.message());
    if (ec == net::error::operation_aborted || !acceptor_.is_open()) {
      return;
    }
    if (!accept_failing_) {
      accept_failing_ = true;
      logger_->warn(utl::WEB,
                    148,
                    "Cannot accept connections ({}); retrying.",
                    ec.message());
    }
    retry_timer_.expires_after(kAcceptRetryDelay);
    retry_timer_.async_wait(
        [self = shared_from_this()](const beast::error_code& wait_ec) {
          if (!wait_ec && self->acceptor_.is_open()) {
            self->do_accept();
          }
        });
    return;
  }
  accept_failing_ = false;
  // Like the acceptor's: not inherited by a browser or a Tcl `exec`.
  fcntl(socket.native_handle(), F_SETFD, FD_CLOEXEC);
  if (auto slot = connections_->tryAcquire()) {
    // Route through DetectSession to handle both HTTP and WebSocket
    std::make_shared<DetectSession>(std::move(socket),
                                    ioc_.get_executor(),
                                    generator_,
                                    tcl_eval_,
                                    timing_report_,
                                    clock_report_,
                                    logger_,
                                    viewer_hook_,
                                    max_in_flight_,
                                    auth_,
                                    limits_,
                                    std::move(slot),
                                    field_solver_)
        ->run();
  } else {
    // Only the first refusal warns; the rest are debug output.
    if (!refusal_warned_.exchange(true)) {
      logger_->warn(utl::WEB,
                    138,
                    "Refused a connection: {} are already open; further "
                    "refusals: set_debug_level WEB http 1.",
                    limits_.max_connections);
    } else {
      debugPrint(logger_,
                 utl::WEB,
                 "http",
                 1,
                 "Refused a connection: {} are already open.",
                 limits_.max_connections);
    }
    beast::error_code ignored;
    socket.close(ignored);
  }
  do_accept();
}

//------------------------------------------------------------------------------
// WebServer
//------------------------------------------------------------------------------

WebServer::WebServer(odb::dbDatabase* db,
                     sta::dbSta* sta,
                     utl::Logger* logger,
                     Tcl_Interp* interp,
                     fsv::FieldSolver* field_solver)
    : db_(db),
      sta_(sta),
      logger_(logger),
      interp_(interp),
      field_solver_(field_solver),
      num_threads_(1),
      tcl_eval_(std::make_shared<TclEvaluator>(interp, logger)),
      script_view_(std::make_unique<ScriptView>(db, logger))
{
  web::Gui::get()->setScriptView(script_view_.get());
}

void WebServer::setThreadCount(int num_threads)
{
  num_threads_ = num_threads;
  if (generator_) {
    generator_->setThreadCount(num_threads);
  }
}

TileGenerator& WebServer::ensureGenerator()
{
  if (!generator_) {
    generator_ = std::make_shared<TileGenerator>(db_, sta_, logger_);
    generator_->setThreadCount(num_threads_);
  }
  return *generator_;
}

// Defined here (not in web_serve.cpp) so the destructor's TU does not
// pull in web_serve.cpp's web::Gui::get() references — keeps WebServer
// usable from tests that don't link the full gui library.
void WebServer::stopAndJoinIoThreads()
{
  if (ioc_) {
    ioc_->stop();
  }
  // ioc_->stop() unblocks the workers, so the one joinUnlessSelf detaches (when
  // stop() runs on a worker) finishes on its own.
  for (auto& t : threads_) {
    joinUnlessSelf(t);
  }
  threads_.clear();
}

WebServer::~WebServer()
{
  // Wake any thread blocked in waitForStop() so it can return before
  // we tear down the io_context.
  {
    std::lock_guard<std::mutex> lock(stop_mutex_);
    stop_requested_ = true;
  }
  stop_cv_.notify_one();

  // The destructor fires during Tcl_Exit → atexit → ~OpenRoad chain.
  // By this point the Tcl interpreter is partially torn down and static
  // objects may be destroyed.  We avoid the full stop() path (which
  // tears down boost::asio's reactor and would crash on residual async
  // handlers referencing destroyed statics) — the OS reclaims memory
  // and sockets at process exit, so we only need to release the worker
  // threads so the process can actually exit.
  stopAndJoinIoThreads();
  if (shutdown_listener_) {
    shutdown_listener_();
    shutdown_listener_ = {};
  }
  // Release without destroying — ~io_context() crashes because
  // reactor::shutdown() destroys pending async operations whose
  // handlers reference the dying reactor.  The OS reclaims at exit.
  (void) ioc_.release();  // NOLINT(bugprone-unused-return-value)
  // Remove the WebLogSink from the Logger before leaking viewer_hook_: the
  // sink holds a raw pointer into the hook and the CLI thread may still emit
  // log lines.  In the normal path stop() already did this (log_sink_ is
  // null here); this covers paths where serve()/stop() never ran — e.g.
  // initLogger() registered the sink but read_db failed and exited.  logger_
  // outlives us: ~OpenRoad deletes web_server_ before logger_.
  if (log_sink_) {
    logger_->removeSink(log_sink_);
    log_sink_.reset();
  }
  // The script view goes with us, so nothing may reach it afterwards.
  if (web::Gui::get()->getScriptView() == script_view_.get()) {
    web::Gui::get()->setScriptView(nullptr);
  }
  if (viewer_hook_) {
    viewer_hook_->setRendererControls(nullptr);
  }
  // Also leak viewer_hook_ — it may be referenced by Gui's
  // headless_viewer_ pointer which outlives us (static singleton).
  (void) viewer_hook_.release();  // NOLINT(bugprone-unused-return-value)
}

static std::string base64Encode(const std::vector<unsigned char>& data)
{
  static const char kChars[]
      = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve((data.size() + 2) / 3 * 4);
  for (size_t i = 0; i < data.size(); i += 3) {
    const unsigned b0 = data[i];
    const unsigned b1 = (i + 1 < data.size()) ? data[i + 1] : 0;
    const unsigned b2 = (i + 2 < data.size()) ? data[i + 2] : 0;
    result += kChars[b0 >> 2];
    result += kChars[((b0 & 3) << 4) | (b1 >> 4)];
    result
        += (i + 1 < data.size()) ? kChars[((b1 & 0xF) << 2) | (b2 >> 6)] : '=';
    result += (i + 2 < data.size()) ? kChars[b2 & 0x3F] : '=';
  }
  return result;
}

void WebServer::saveReport(const std::string& filename,
                           const int max_setup,
                           const int max_hold)
{
  // Create/init the tile generator.
  ensureGenerator().eagerInit();

  odb::dbBlock* block = generator_->getBlock();
  const std::vector<odb::dbBlock*> design_blocks = generator_->blocks();
  if (design_blocks.empty()) {
    logger_->error(utl::WEB, 35, "No design loaded.");
    return;
  }

  // Inflated before the file is opened, so a blob that fails to inflate
  // leaves no half-written report behind.
  const EmbeddedAsset* page = findEmbeddedAsset("/index.html");
  const std::string report_head = reportHead(page ? assetText(*page) : "");
  if (report_head.empty()) {
    logger_->error(
        utl::WEB, 118, "The embedded viewer page has no saved-report block.");
  }
  const std::string report_js = assetText(kReportJS);
  // The report carries the bundled libraries' code, so their licences too.
  const EmbeddedAsset* licenses_asset
      = findEmbeddedAsset("/THIRD_PARTY_LICENSES.txt");
  if (!licenses_asset) {
    logger_->error(
        utl::WEB, 117, "The embedded third-party licences are missing.");
    return;
  }
  const std::string licenses = htmlCommentSafe(assetText(*licenses_asset));

  std::ofstream out(filename);
  if (!out) {
    logger_->error(utl::WEB, 31, "Cannot open file: {}", filename);
    return;
  }

  // ── Serialize JSON cache responses ──

  std::string setup_json, hold_json, hist_setup, hist_hold, filters;
  std::vector<TimingPathSummary> setup_paths, hold_paths;
  if (sta_) {
    TimingReport report(sta_);
    setup_paths = report.getReport(true, max_setup);
    hold_paths = report.getReport(false, max_hold);
    setup_json = boost::json::serialize(serializeTimingPaths(setup_paths));
    hold_json = boost::json::serialize(serializeTimingPaths(hold_paths));
    hist_setup = boost::json::serialize(
        serializeSlackHistogram(report.getSlackHistogram(true)));
    hist_hold = boost::json::serialize(
        serializeSlackHistogram(report.getSlackHistogram(false)));
    filters = boost::json::serialize(
        serializeChartFilters(report.getChartFilters()));
  } else {
    logger_->warn(utl::WEB, 30, "No STA data — timing sections will be empty.");
    setup_json = boost::json::serialize(serializeTimingPaths({}));
    hold_json = setup_json;
    hist_setup = boost::json::serialize(serializeSlackHistogram({}));
    hist_hold = hist_setup;
    filters = boost::json::serialize(serializeChartFilters({}));
  }
  // Net fanout histogram depends only on odb, so it's always populated.
  const std::string hist_fanout = boost::json::serialize(
      serializeFanoutHistogram(computeFanoutHistogram(design_blocks)));
  const std::string tech_json
      = boost::json::serialize(serializeTechResponse(*generator_));
  const std::string bounds_json
      = boost::json::serialize(serializeBoundsResponse(*generator_, true));

  // ── Serialize module hierarchy ──

  // HierarchyReport walks one block's module tree, which a 3DBlox top lacks.
  if (!block) {
    logger_->warn(utl::WEB,
                  77,
                  "Multi-die design: the module hierarchy section will be "
                  "empty, it is not aggregated across chiplets yet.");
  }
  // Read before the walk; see TileGenerator::setInstGroups.
  const uint64_t search_revision = generator_->searchRevision();
  HierarchyReport hier_report(block, sta_);
  auto hier_result = hier_report.getReport();

  const std::string hierarchy_json
      = boost::json::serialize(serializeHierarchyResult(hier_result));

  // ── Serialize group (cluster) hierarchy ──

  GroupReport group_report(block);
  auto group_result = group_report.getReport();
  const std::string groups_json
      = boost::json::serialize(serializeGroupResult(group_result));

  // The tiles below are rendered in-process, so the module overlay baked into
  // them reads the same mapping the live viewer would.
  if (hier_result.name_grouped) {
    generator_->setInstGroups(block,
                              std::make_shared<const std::vector<uint32_t>>(
                                  std::move(hier_result.inst_group)),
                              search_revision);
  }

  // Not via TileGenerator::defaultModuleColors(): both reports are already
  // built above, and going through the generator would walk each tree again.
  auto module_colors = computeDefaultModuleColors(hier_result);
  const std::map<uint32_t, Color>* mod_colors_ptr
      = module_colors.empty() ? nullptr : &module_colors;
  auto group_colors = computeDefaultGroupColors(group_result);
  const std::map<uint32_t, Color>* group_colors_ptr
      = group_colors.empty() ? nullptr : &group_colors;

  // ── Render tiles at a fixed zoom level ──

  // Pick z so the design fits in a typical panel (~500px).
  // In Leaflet CRS.Simple, the design spans 256 units = 256*2^z pixels.
  // z=1 → 512px, a good fit for most panel sizes.
  constexpr int kZ = 1;
  const int num_tiles = 1 << kZ;

  TileVisibility vis;
  // The renderer gates these overlays on the flags, so the pre-rendered tiles
  // must be produced with them on or the saved HTML caches empty ones.
  vis.module_view = true;
  vis.cluster_view = true;

  // An image the renderer drew nothing into.  Asked of the encoding rather than
  // of its size: the tile entry points hand back one shared buffer per size for
  // a fully transparent image, so this is exact, where a byte threshold has to
  // be re-derived whenever the encoder changes.  An empty vector is a failed
  // encode, not a blank image, and is dropped either way.
  auto is_blank = [](const std::vector<unsigned char>& png) {
    return png.empty() || TileGenerator::isBlankTilePng(png);
  };

  // In the z order save_image composites them, derived from `vis`, so a new
  // layer is cached here without this code learning about it.  Both overlays
  // are in it already: the flags above are on.
  std::vector<PaintLayer> all_layers
      = TileGenerator::saveImageLayerOrder(vis, generator_->paintOrderLayers());
  // An overlay with no colors renders nothing, so caching its tiles would only
  // grow the HTML.
  std::erase_if(all_layers, [&](const PaintLayer& e) {
    return (e.layer == "_modules" && mod_colors_ptr == nullptr)
           || (e.layer == "_clusters" && group_colors_ptr == nullptr);
  });

  // Collect non-empty tiles as "[chiplet|]layer/z/x/y" -> base64.  Must match
  // the key WebSocketManager._cacheRequest builds.
  std::vector<std::pair<std::string, std::string>> tile_entries;
  TileVisibility scoped_vis = vis;
  const auto extents = generator_->layerExtents();
  // World rect of each tile, indexed [ty][tx] with ty as Leaflet counts it.
  const odb::Rect bounds = generator_->getBounds();
  std::vector<std::vector<odb::Rect>> tile_rects(num_tiles);
  for (int ty = 0; ty < num_tiles; ++ty) {
    for (int tx = 0; tx < num_tiles; ++tx) {
      tile_rects[ty].push_back(
          TileGenerator::tileWorldRect(bounds, kZ, tx, num_tiles - 1 - ty));
    }
  }
  for (const PaintLayer& entry : all_layers) {
    scoped_vis.chiplet = entry.chiplet;
    const std::string prefix = entry.chiplet.empty()
                                   ? entry.layer
                                   : entry.chiplet + "|" + entry.layer;
    for (int ty = 0; ty < num_tiles; ++ty) {
      for (int tx = 0; tx < num_tiles; ++tx) {
        if (!TileGenerator::rowMayDraw(
                *extents, entry, tile_rects[ty][tx], scoped_vis)) {
          continue;
        }
        auto png = generator_->generateTile(entry.layer,
                                            kZ,
                                            tx,
                                            ty,
                                            scoped_vis,
                                            {},
                                            {},
                                            {},
                                            {},
                                            mod_colors_ptr,
                                            group_colors_ptr);
        if (!is_blank(png)) {
          std::string key = prefix + "/" + std::to_string(kZ) + "/"
                            + std::to_string(tx) + "/" + std::to_string(ty);
          tile_entries.emplace_back(std::move(key), base64Encode(png));
        }
      }
    }
  }

  logger_->info(
      utl::WEB, 33, "Cached {} tiles at zoom {}.", tile_entries.size(), kZ);

  // ── Render per-path overlay images ──

  const std::vector<ChipletNode>& chiplets = generator_->chiplets();
  auto render_path_overlays = [&](const std::vector<TimingPathSummary>& paths) {
    std::vector<std::string> overlays;
    for (const auto& path : paths) {
      std::vector<ColoredRect> rects;
      std::vector<FlightLine> lines;
      collectTimingPathShapes(chiplets, path, rects, lines);
      const int overlay_px = 256 * (1 << kZ);
      auto png = generator_->renderOverlayPng(overlay_px, rects, lines);
      // An empty string is the report's "this path has no overlay" marker.  A
      // path with no shapes at all already renders to no bytes, but one whose
      // shapes all fall outside the die area renders to a blank image, and the
      // size threshold this replaced could not see that: it was derived for a
      // 256 px tile (transparent, exactly 102 bytes) and these are 512 px,
      // where a blank one is 125.
      if (is_blank(png)) {
        overlays.emplace_back();
      } else {
        overlays.push_back(base64Encode(png));
      }
    }
    return overlays;
  };
  const auto setup_overlays = render_path_overlays(setup_paths);
  const auto hold_overlays = render_path_overlays(hold_paths);

  // Entries stay index-aligned with the paths, so an unrenderable path leaves
  // an empty slot; only count the ones that actually carry an image.
  auto count_rendered = [](const std::vector<std::string>& overlays) {
    return std::ranges::count_if(
        overlays, [](const std::string& png) { return !png.empty(); });
  };
  logger_->info(utl::WEB,
                34,
                "Rendered {} setup + {} hold path overlays.",
                count_rendered(setup_overlays),
                count_rendered(hold_overlays));

  // ── Write the HTML ──

  // HTML head: the served page's stylesheets, icons inlined as data: URIs, so
  // the file opens with no server and no network.
  out << R"(<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>OpenROAD Timing Report</title>
<!--
)" << licenses
      << R"(
-->
)" << report_head
      << R"(
</head>
<body>
<div id="menu-bar"></div>
<div id="gl-container"></div>
<div id="websocket-status"></div>
<div id="loading-overlay" style="display:none">
  <div class="loading-overlay-content">
    <div class="spinner"></div>
    <span>Loading shapes…</span>
  </div>
</div>
<script>
window.__STATIC_CACHE__ = )";

  // The whole cache object goes through scriptSafeJson once: none of it may
  // end the <script> block early.
  std::ostringstream cache;
  cache << R"({
  zoom: )"
        << kZ << R"(,
  json: {
    "tech": )"
        << tech_json << R"(,
    "bounds": )"
        << bounds_json << R"(,
    "heatmaps": {"active":"","heatmaps":[]},
    "timing_report:setup": )"
        << setup_json << R"(,
    "timing_report:hold": )"
        << hold_json << R"(,
    "slack_histogram:setup": )"
        << hist_setup << R"(,
    "slack_histogram:hold": )"
        << hist_hold << R"(,
    "fanout_histogram": )"
        << hist_fanout << R"(,
    "chart_filters": )"
        << filters << R"(,
    "module_hierarchy": )"
        << hierarchy_json << R"(,
    "group_hierarchy": )"
        << groups_json << R"(
  },
  tiles: {)";

  // Emit tile entries.  Use boost::json::serialize for the key to escape
  // special characters consistently (the value side is already base64).
  for (size_t i = 0; i < tile_entries.size(); ++i) {
    if (i > 0) {
      cache << ",";
    }
    cache << "\n    "
          << boost::json::serialize(boost::json::value(tile_entries[i].first))
          << ":\"" << tile_entries[i].second << "\"";
  }

  cache << R"(
  },
  overlays: {
    setup: [)";
  for (size_t i = 0; i < setup_overlays.size(); ++i) {
    if (i > 0) {
      cache << ",";
    }
    if (setup_overlays[i].empty()) {
      cache << "null";
    } else {
      cache << "\"" << setup_overlays[i] << "\"";
    }
  }
  cache << R"(],
    hold: [)";
  for (size_t i = 0; i < hold_overlays.size(); ++i) {
    if (i > 0) {
      cache << ",";
    }
    if (hold_overlays[i].empty()) {
      cache << "null";
    } else {
      cache << "\"" << hold_overlays[i] << "\"";
    }
  }
  cache << R"(]
  }
})";
  out << scriptSafeJson(cache.str()) << R"(;
</script>
)" <<  // Deferred like the served page's app.min.js: golden-layout will not
       // lay out a page that is still being parsed.
      R"(<script type="module">
)" << report_js
      << R"(
</script>
</body>
</html>
)";

  out.close();
  logger_->info(utl::WEB, 32, "Saved timing report to {}", filename);
}

namespace {
// Nearest-neighbor resample of a top-down RGBA8 buffer into a dw x dh canvas,
// preserving aspect ratio (fit + center, black letterbox) — matches the Qt
// GUI's QImage::scaled(..., KeepAspectRatio).  Used to fit later GIF frames
// into the dimensions locked by the first frame without distortion.
std::vector<unsigned char> resampleRgba(const std::vector<unsigned char>& src,
                                        int sw,
                                        int sh,
                                        int dw,
                                        int dh)
{
  // Opaque-black background (GIF ignores alpha, so use RGB black + full alpha).
  std::vector<unsigned char> dst(4UL * dw * dh, 0);
  for (size_t i = 3; i < dst.size(); i += 4) {
    dst[i] = 255;
  }
  if (sw <= 0 || sh <= 0) {
    return dst;
  }
  // Largest integer size that fits in dw x dh while preserving aspect.
  const double scale
      = std::min(static_cast<double>(dw) / sw, static_cast<double>(dh) / sh);
  const int fw = std::clamp(static_cast<int>(std::lround(sw * scale)), 1, dw);
  const int fh = std::clamp(static_cast<int>(std::lround(sh * scale)), 1, dh);
  const int off_x = (dw - fw) / 2;
  const int off_y = (dh - fh) / 2;
  for (int y = 0; y < fh; ++y) {
    const int sy = std::min(sh - 1, y * sh / fh);
    for (int x = 0; x < fw; ++x) {
      const int sx = std::min(sw - 1, x * sw / fw);
      const size_t s = (static_cast<size_t>(sy) * sw + sx) * 4;
      const size_t d = (static_cast<size_t>(off_y + y) * dw + (off_x + x)) * 4;
      for (int c = 0; c < 4; ++c) {
        dst[d + c] = src[s + c];
      }
    }
  }
  return dst;
}

// The web renderer writes only PNG.  Like Qt's Utils::fixImagePath, a path
// with another extension gets ".png" added rather than PNG bytes under it.
std::string pngPath(const std::string& filename, utl::Logger* logger)
{
  std::string ext = std::filesystem::path(filename).extension().string();
  std::ranges::transform(
      ext, ext.begin(), [](unsigned char c) { return std::tolower(c); });
  if (ext == ".png") {
    return filename;
  }
  const std::string fixed = filename + ".png";
  logger->warn(utl::WEB,
               132,
               "File path does not end with .png, new path is: {}",
               fixed);
  return fixed;
}

// The background a saved image or GIF frame carries behind the layers.  Tiles
// are rasterized on transparency so they can be composited in any order, but
// save_image reproduces a *view*, and the Qt GUI fills the uncovered pixels
// with DisplayControls' background (black by default) -- so leaving them
// transparent is what made `save_image -web` and `save_image` of the same
// design disagree.
//
// Both web themes set --bg-map to #000 as well, so black is the answer unless
// a client overrode it: that override reaches us as or_bg_color in the display
// state the viewer syncs (theme.js setBackgroundColor), in the "#rrggbb" form
// isValidHexColor enforces.
Color viewerBackground(const WebViewerHook* hook)
{
  constexpr Color kBlack{.r = 0, .g = 0, .b = 0, .a = 255};
  if (hook == nullptr) {
    return kBlack;
  }
  // The snapshot is {"version":1,"entries":{"or_bg_color":"#rrggbb",...}}.
  std::error_code ec;
  const boost::json::value state
      = boost::json::parse(hook->getDisplayState(), ec);
  const auto* color
      = ec ? nullptr : state.find_pointer("/entries/or_bg_color", ec);
  Color parsed{};
  if (color != nullptr && color->is_string()
      && parseHexColor(color->get_string(), parsed)) {
    return parsed;
  }
  return kBlack;
}

// A background a script chose wins over the one a browser synced.
Color imageBackground(const ScriptView::Frame& frame, const WebViewerHook* hook)
{
  if (frame.background) {
    return toTileColor(*frame.background);
  }
  return viewerBackground(hook);
}

// What save_image -web draws: the script view with the -display_option
// settings on top.
struct ScriptImage
{
  TileVisibility vis;
  Color background;
  ImageOverlays overlays;
};

ScriptImage scriptImage(ScriptView& view,
                        const WebViewerHook* hook,
                        const std::map<std::string, bool>& display_settings)
{
  ScriptView::Frame frame = view.frame(display_settings);
  TileVisibility vis = frame.vis;
  const Color background = imageBackground(frame, hook);
  return {
      .vis = std::move(vis),
      .background = background,
      .overlays = buildImageOverlays(std::move(frame)),
  };
}
}  // namespace

void WebServer::saveImage(const std::string& filename,
                          const int x0,
                          const int y0,
                          const int x1,
                          const int y1,
                          const int width_px,
                          const double dbu_per_pixel,
                          const std::map<std::string, bool>& display_settings)
{
  // Create generator on demand (server may not be running).
  ensureGenerator().eagerInit();

  const odb::Rect region(x0, y0, x1, y1);
  const ScriptImage image
      = scriptImage(*script_view_, viewer_hook_.get(), display_settings);
  generator_->saveImage(pngPath(filename, logger_),
                        region,
                        width_px,
                        dbu_per_pixel,
                        image.vis,
                        image.background,
                        &image.overlays);
}

namespace {

// Parse a color given as "#rgb", "#rrggbb", or a small set of names.
// Defaults to opaque white on empty/unknown input.
Color parseColorString(const std::string& s)
{
  Color c{.r = 255, .g = 255, .b = 255, .a = 255};
  if (s.empty()) {
    return c;
  }
  std::string lower;
  lower.reserve(s.size());
  for (char ch : s) {
    lower.push_back(static_cast<char>(std::tolower(ch)));
  }
  static const std::map<std::string, Color> kNamed = {
      {"white", {255, 255, 255, 255}},
      {"black", {0, 0, 0, 255}},
      {"red", {255, 0, 0, 255}},
      {"green", {0, 255, 0, 255}},
      {"blue", {0, 0, 255, 255}},
      {"yellow", {255, 255, 0, 255}},
      {"cyan", {0, 255, 255, 255}},
      {"magenta", {255, 0, 255, 255}},
  };
  const auto it = kNamed.find(lower);
  if (it != kNamed.end()) {
    return it->second;
  }
  if (lower[0] == '#') {
    lower.erase(0, 1);
  }
  auto hex = [](const std::string& h) {
    return static_cast<unsigned char>(std::strtol(h.c_str(), nullptr, 16));
  };
  if (lower.size() == 6) {
    c.r = hex(lower.substr(0, 2));
    c.g = hex(lower.substr(2, 2));
    c.b = hex(lower.substr(4, 2));
  } else if (lower.size() == 3) {
    c.r = hex(std::string(2, lower[0]));
    c.g = hex(std::string(2, lower[1]));
    c.b = hex(std::string(2, lower[2]));
  }
  return c;
}

}  // namespace

// Push the current label set to every connected client.  Labels sit outside
// ODB, so no design-change callback fires for them and a Tcl-driven edit
// would otherwise leave every open browser showing the old set.  A no-op
// before serve(), where there is nobody to tell.
void WebServer::broadcastLabels()
{
  if (!viewer_hook_ || !generator_) {
    return;
  }
  boost::json::object msg;
  msg["type"] = "labels_changed";
  msg["labels"] = generator_->labelsJson();
  viewer_hook_->sessions().broadcast(boost::json::serialize(msg));
}

std::string WebServer::addLabel(const int x,
                                const int y,
                                const std::string& text,
                                const std::string& anchor,
                                const std::string& color,
                                const int size,
                                const std::string& name)
{
  ensureGenerator();
  // Reject an unknown anchor rather than silently centring the label, which
  // reads as "the option did nothing".  Qt's add_label errors the same way
  // (GUI-45); listing the choices saves a trip to the manual over a typo.
  const std::string anchor_name = anchor.empty() ? "center" : anchor;
  if (!isValidAnchor(anchor_name)) {
    std::string choices;
    for (const std::string& n : anchorNames()) {
      if (!choices.empty()) {
        choices += ", ";
      }
      choices += n;
    }
    logger_->error(utl::WEB,
                   58,
                   "Anchor not recognized: {}. Expected one of: {}.",
                   anchor_name,
                   choices);
  }
  const std::string result = generator_->addLabel(
      {x, y}, text, parseColorString(color), size, anchor_name, name);
  if (result.empty()) {
    logger_->warn(utl::WEB, 57, "Label name '{}' already exists.", name);
  } else {
    broadcastLabels();
  }
  return result;
}

void WebServer::deleteLabel(const std::string& name)
{
  if (generator_ && generator_->deleteLabel(name)) {
    broadcastLabels();
  }
}

void WebServer::clearLabels()
{
  if (generator_) {
    generator_->clearLabels();
    broadcastLabels();
  }
}

// A session builds its heat-map instances once, in its constructor, from
// web::getRegisteredHeatMapSources().  Registering a source afterwards is
// therefore invisible to the clients already connected, so tell them to
// re-request the set.  The push carries no payload: the instance still has
// to be created per session, which handleHeatMaps does on the round-trip.
void WebServer::broadcastHeatMapsChanged()
{
  if (!viewer_hook_) {
    return;
  }
  boost::json::object msg;
  msg["type"] = "heatmaps_changed";
  viewer_hook_->sessions().broadcast(boost::json::serialize(msg));
}

std::string WebServer::loadChipletHeatMap(const std::string& file_path)
{
  TileGenerator& gen = ensureGenerator();

  // Row 0 = (chiplet_name, heatmap_name); rows 1+ = x0,y0,x1,y1,value.
  const auto csv_rows = utl::readCsv(file_path, logger_);
  if (csv_rows.empty()) {
    logger_->error(utl::WEB, 111, "No data in CSV file: {}", file_path);
  }
  if (csv_rows[0].size() != 2) {
    logger_->error(utl::WEB,
                   112,
                   "Invalid CSV file: {} - expected 2 columns in first row; "
                   "(chiplet_name, heatmap_name), got {}",
                   file_path,
                   csv_rows[0].size());
  }
  const std::string chiplet_name = csv_rows[0][0];
  const std::string heat_map_name = csv_rows[0][1];
  const auto parse_cell = [&](const std::string& cell, const size_t row) {
    const char* begin = cell.c_str();
    char* end = nullptr;
    const double value = std::strtod(begin, &end);
    if (end == begin || end != begin + cell.size() || !std::isfinite(value)) {
      logger_->error(utl::WEB,
                     114,
                     "Invalid CSV file: {} - row {} has an invalid number {}",
                     file_path,
                     row,
                     cell);
    }
    return value;
  };

  std::vector<web::ExternalHeatMapDataSource::Entry> data;
  data.reserve(csv_rows.size() - 1);
  for (size_t i = 1; i < csv_rows.size(); ++i) {
    const auto& row = csv_rows[i];
    if (row.size() != 5) {
      logger_->error(
          utl::WEB,
          113,
          "Invalid CSV file: {} - expected 5 columns in row {}, got {}",
          file_path,
          i,
          row.size());
    }
    data.push_back({parse_cell(row[0], i),
                    parse_cell(row[1], i),
                    parse_cell(row[2], i),
                    parse_cell(row[3], i),
                    parse_cell(row[4], i)});
  }

  // collectChiplets() is what the renderer itself places chiplets with, so
  // resolving here means the heat map lands exactly where the chiplet is
  // drawn.  Match on the hierarchical path only: it is the one identifier
  // guaranteed unique when a master is placed more than once.
  const ChipletNode* node = nullptr;
  std::string known;
  for (const ChipletNode& candidate : gen.chiplets()) {
    if (!known.empty()) {
      known += ", ";
    }
    known += candidate.path;
    if (candidate.path == chiplet_name) {
      node = &candidate;
      break;
    }
  }
  if (node == nullptr) {
    logger_->error(utl::WEB,
                   115,
                   "Chiplet {} not found in the loaded design. Known: [{}]",
                   chiplet_name,
                   known);
  }

  const std::string short_name
      = "Chiplet_" + std::to_string(++chiplet_heat_map_count_);
  // The factory runs once per viewer session, so the parsed rows have to
  // outlive this call and cannot be moved out of the capture.  Hand every
  // instance the same immutable list instead of copying it per session.
  auto entries = std::make_shared<
      const std::vector<web::ExternalHeatMapDataSource::Entry>>(
      std::move(data));
  odb::dbChip* const chip = node->chip;
  const odb::dbTransform transform = node->world_xfm;
  web::registerHeatMapSource(
      heat_map_name,
      short_name,
      "WebChipletHeatMap" + short_name,
      [logger = logger_,
       heat_map_name,
       short_name,
       entries = std::move(entries),
       chip,
       transform] {
        auto source = std::make_shared<web::ExternalHeatMapDataSource>(
            logger, heat_map_name, short_name, entries);
        source->setChip(chip);
        source->setTransform(transform);
        return source;
      });

  broadcastHeatMapsChanged();
  return short_name;
}

void WebServer::saveDisplayControls(const std::string& filename)
{
  if (!viewer_hook_) {
    logger_->error(utl::WEB, 51, "Web server is not running.");
    return;
  }
  const std::string state = viewer_hook_->getDisplayState();
  if (state.empty()) {
    logger_->warn(utl::WEB,
                  44,
                  "No display state has been received from a client yet; "
                  "open the web viewer before saving.");
    return;
  }
  std::ofstream out(filename);
  if (!out) {
    logger_->error(utl::WEB, 45, "Cannot open {} for writing.", filename);
    return;
  }
  out << state;
  // Opening the file succeeding says nothing about the write: a full disk or a
  // quota surfaces only here, and reporting success would leave a truncated
  // file behind.  close() flushes, so check after it.
  out.close();
  if (!out) {
    logger_->error(
        utl::WEB, 53, "Failed writing display controls to {}.", filename);
    return;
  }
  logger_->info(utl::WEB, 46, "Saved display controls to {}.", filename);
}

void WebServer::restoreDisplayControls(const std::string& filename)
{
  if (!viewer_hook_) {
    logger_->error(utl::WEB, 47, "Web server is not running.");
    return;
  }
  std::ifstream in(filename);
  if (!in) {
    logger_->error(utl::WEB, 48, "Cannot open {}.", filename);
    return;
  }
  const std::string state((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
  boost::json::value parsed;
  try {
    parsed = boost::json::parse(state);
  } catch (const std::exception& e) {
    logger_->error(utl::WEB,
                   49,
                   "Invalid display-controls JSON in {}: {}",
                   filename,
                   e.what());
    return;
  }
  // Validate the shape here, at the file boundary, so the client can trust
  // what it is handed: it writes these values straight into document.cookie,
  // where a ';' would inject cookie attributes, and a JSON number or boolean
  // would silently change a key's meaning.  Rejecting loudly beats a restore
  // that half-applies.
  const auto* root = parsed.if_object();
  const auto* entries_value
      = root != nullptr ? root->if_contains("entries") : nullptr;
  const boost::json::object* entries
      = entries_value != nullptr ? entries_value->if_object() : nullptr;
  if (entries == nullptr) {
    logger_->error(utl::WEB,
                   52,
                   "Invalid display-controls state in {}: expected an "
                   "\"entries\" object.",
                   filename);
    return;
  }
  // One error site for every way an entry can be unusable, so the reason is
  // carried as text rather than burning a message id per case.  error() does
  // not return, so reporting at the point of detection needs no loop-carried
  // state.
  for (const auto& [key, value] : *entries) {
    const char* reason = nullptr;
    if (!value.is_string()) {
      reason = "is not a string";
    } else if (const std::string_view text = value.get_string();
               text.find_first_of(";\r\n") != std::string_view::npos) {
      // Cookie delimiters would let the file forge attributes on the cookies
      // the client writes these into.  No legitimate value carries them: the
      // cookie-backed ones are URI-encoded by their writers, the rest is JSON.
      reason = "contains a ';', CR or LF";
    }
    if (reason != nullptr) {
      logger_->error(utl::WEB,
                     54,
                     "Invalid display-controls state in {}: entry \"{}\" {}.",
                     filename,
                     std::string(key),
                     reason);
    }
  }

  boost::json::object msg;
  msg["type"] = "restore_display_state";
  msg["state"] = std::move(parsed);
  viewer_hook_->sessions().broadcast(boost::json::serialize(msg));
  logger_->info(utl::WEB, 50, "Restored display controls from {}.", filename);
}

void WebServer::setDisplayState(std::string json)
{
  if (viewer_hook_) {
    viewer_hook_->setDisplayState(std::move(json));
  }
}

// One open animated-GIF stream.  Defined here (not in web.h) so the public
// header stays free of the GifEncoder type.
struct WebGif
{
  std::string filename;
  GifEncoder encoder;
  int width = -1;
  int height = -1;
  int frame_count = 0;
};

namespace {
// Resolve a GIF stream by key (default = most-recent).  Reports the resolved
// index via *out_idx and returns nullptr when the key is out of range or the
// slot was closed; the caller logs the error (with a literal message id).
WebGif* resolveGif(std::vector<std::unique_ptr<WebGif>>& gifs,
                   std::optional<int> key,
                   int* out_idx)
{
  const int idx = key.value_or(static_cast<int>(gifs.size()) - 1);
  *out_idx = idx;
  if (idx < 0 || idx >= static_cast<int>(gifs.size()) || !gifs[idx]) {
    return nullptr;
  }
  return gifs[idx].get();
}
}  // namespace

int WebServer::gifStart(const std::string& filename)
{
  if (filename.empty()) {
    logger_->error(utl::WEB, 69, "GIF filename is empty.");
    return -1;
  }
  auto gif = std::make_unique<WebGif>();
  gif->filename = filename;
  gifs_.push_back(std::move(gif));
  return static_cast<int>(gifs_.size()) - 1;
}

void WebServer::gifAddFrame(std::optional<int> key,
                            const odb::Rect& region,
                            const int width_px,
                            const double dbu_per_pixel,
                            std::optional<int> delay,
                            const std::map<std::string, bool>& display_settings)
{
  int idx = 0;
  WebGif* gif = resolveGif(gifs_, key, &idx);
  if (gif == nullptr) {
    logger_->error(utl::WEB, 70, "No active GIF for key {}.", idx);
    return;
  }

  // Create generator on demand (server may not be running).  eagerInit()
  // rebuilds the spatial index, so run it only once per stream (first frame);
  // the design is static across a GIF's frames.
  ensureGenerator();
  if (gif->frame_count == 0) {
    generator_->eagerInit();
  }

  const ScriptImage image
      = scriptImage(*script_view_, viewer_hook_.get(), display_settings);
  int w = 0;
  int h = 0;
  std::vector<unsigned char> rgba
      = generator_->renderImageBuffer(region,
                                      width_px,
                                      dbu_per_pixel,
                                      image.vis,
                                      image.background,
                                      &w,
                                      &h,
                                      &image.overlays);

  const int d = delay.value_or(kDefaultGifDelay);
  if (gif->frame_count == 0) {
    // First frame locks the GIF dimensions.
    gif->width = w;
    gif->height = h;
    if (!gif->encoder.begin(gif->filename, w, h, d)) {
      const std::string filename = gif->filename;  // `gif` dies with the slot
      gifs_[idx].reset();
      logger_->error(utl::WEB, 71, "Failed to open GIF file {}.", filename);
    }
  } else if (w != gif->width || h != gif->height) {
    // Later frames are scaled to match the first (like gui's QImage::scaled).
    rgba = resampleRgba(rgba, w, h, gif->width, gif->height);
  }

  if (!gif->encoder.addFrame(rgba, gif->width, gif->height, d)) {
    gifs_[idx].reset();
    logger_->error(utl::WEB, 72, "Failed to write GIF frame.");
  }
  ++gif->frame_count;
}

void WebServer::gifEnd(std::optional<int> key)
{
  int idx = 0;
  WebGif* gif = resolveGif(gifs_, key, &idx);
  if (gif == nullptr) {
    logger_->error(utl::WEB, 73, "No active GIF for key {}.", idx);
    return;
  }
  if (gif->frame_count == 0) {
    logger_->warn(
        utl::WEB, 74, "GIF {} has no frames; nothing written.", gif->filename);
    gifs_[idx].reset();
    return;
  }
  const bool written = gif->encoder.end();
  const std::string filename = gif->filename;  // `gif` dies with the slot
  const int frames = gif->frame_count;
  gifs_[idx].reset();
  if (!written) {
    logger_->error(utl::WEB, 127, "Failed to write GIF {}.", filename);
  }
  logger_->info(
      utl::WEB, 75, "Saved animated GIF ({} frames) to {}.", frames, filename);
}

std::string WebServer::addToolbarButton(const std::string& name,
                                        const std::string& text,
                                        const std::string& script,
                                        const std::string& icon,
                                        const std::string& tooltip,
                                        const bool toggle,
                                        const std::string& script_off,
                                        const bool echo)
{
  // Ensure the hook exists even when called from a startup script before
  // serve() (initLogger() is idempotent and creates viewer_hook_).
  initLogger();
  return viewer_hook_->addToolbarButton(
      logger_, name, text, script, icon, tooltip, toggle, script_off, echo);
}

void WebServer::removeToolbarButton(const std::string& name)
{
  initLogger();
  viewer_hook_->removeToolbarButton(name);
}

std::string WebServer::addMenuItem(const std::string& name,
                                   const std::string& path,
                                   const std::string& text,
                                   const std::string& script,
                                   const std::string& shortcut,
                                   const bool echo)
{
  initLogger();
  return viewer_hook_->addMenuItem(
      logger_, name, path, text, script, shortcut, echo);
}

void WebServer::removeMenuItem(const std::string& name)
{
  initLogger();
  viewer_hook_->removeMenuItem(name);
}

ListenerHandle createAndRunListener(
    net::io_context& ioc,
    const Tcp::endpoint& endpoint,
    std::shared_ptr<TileGenerator> generator,
    std::shared_ptr<TclEvaluator> tcl_eval,
    std::shared_ptr<TimingReport> timing_report,
    std::shared_ptr<ClockTreeReport> clock_report,
    utl::Logger* logger,
    WebViewerHook* viewer_hook,
    int max_in_flight,
    std::shared_ptr<SessionAuth> auth,
    const ConnectionLimits limits,
    fsv::FieldSolver* field_solver)
{
  if (!auth) {
    throw std::invalid_argument("createAndRunListener needs a SessionAuth");
  }
  auto listener = std::make_shared<Listener>(ioc,
                                             endpoint,
                                             std::move(generator),
                                             std::move(tcl_eval),
                                             std::move(timing_report),
                                             std::move(clock_report),
                                             logger,
                                             viewer_hook,
                                             max_in_flight,
                                             std::move(auth),
                                             limits,
                                             field_solver);
  listener->run();
  return {.shutdown = [listener]() { listener->close(); },
          .port = listener->port()};
}

}  // namespace web
