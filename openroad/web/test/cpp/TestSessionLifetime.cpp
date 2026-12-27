// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
//
// The web server against a real listener; the other web tests drive the
// handlers directly.

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "boost/asio/buffer.hpp"
#include "boost/asio/io_context.hpp"
#include "boost/asio/ip/address.hpp"
#include "boost/asio/ip/tcp.hpp"
#include "boost/asio/socket_base.hpp"
#include "boost/asio/write.hpp"
#include "boost/beast/core/buffers_to_string.hpp"
#include "boost/beast/core/error.hpp"
#include "boost/beast/core/flat_buffer.hpp"
#include "boost/beast/core/stream_traits.hpp"
#include "boost/beast/http/field.hpp"
#include "boost/beast/websocket/rfc6455.hpp"
#include "boost/beast/websocket/stream.hpp"
#include "boost/beast/websocket/stream_base.hpp"
#include "clock_tree_report.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "request_handler.h"
#include "tile_generator.h"
#include "timing_report.h"
#include "tst/physical_builder.h"
#include "utl/Logger.h"
#include "web/web.h"
#include "web_assets.h"
#include "web_viewer_hook.h"

namespace web {
namespace {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using Tcp = net::ip::tcp;

constexpr const char* kToken = "0123456789abcdef0123456789abcdef";
constexpr const char* kTicket = "fedcba9876543210fedcba9876543210";

// `target` with the access token added to its query.
std::string withToken(const std::string& target)
{
  return target + (target.find('?') == std::string::npos ? "?" : "&")
         + "token=" + kToken;
}

// The status code of a response head; 0 when there is no status line.
int statusOf(const std::string& head)
{
  int code = 0;
  if (!head.starts_with("HTTP/1.1 ")
      || !parseIntExact(std::string_view(head).substr(9, 3), code)) {
    return 0;
  }
  return code;
}

// What every response head must carry.
void expectSecurityHeaders(const std::string& head, const std::string& what)
{
  for (const char* header : {
           "X-Frame-Options: DENY\r\n",
           "X-Content-Type-Options: nosniff\r\n",
           "Referrer-Policy: no-referrer\r\n",
       }) {
    EXPECT_NE(head.find(header), std::string::npos) << what << '\n' << head;
  }
  const size_t csp = head.find("Content-Security-Policy: ");
  ASSERT_NE(csp, std::string::npos) << what << '\n' << head;
  const std::string policy = head.substr(csp, head.find("\r\n", csp) - csp);
  // No inline scripts and no eval: an injected handler does not run.
  for (const char* directive : {
           "script-src 'self';",
           "object-src 'none'",
           "base-uri 'none'",
           "form-action 'none'",
           "frame-ancestors 'none'",
       }) {
    EXPECT_NE(policy.find(directive), std::string::npos)
        << what << ": " << directive << '\n'
        << policy;
  }
  EXPECT_EQ(policy.find("unsafe-eval"), std::string::npos) << what << '\n'
                                                           << policy;
  // The requests' Host is localhost:<port>; pre-CSP3 browsers need the
  // WebSocket named, since their 'self' does not match ws:.
  EXPECT_NE(policy.find("connect-src 'self' ws://localhost:"),
            std::string::npos)
      << what << '\n'
      << policy;
}

// A loopback listener with no design, so eagerInit() returns at once and the
// init thread is often the one to drop a session's last reference.
class ListenerFixture : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    logger_ = std::make_unique<utl::Logger>();
    hook_ = std::make_unique<WebViewerHook>();
    ioc_ = std::make_unique<net::io_context>(ioThreadCount());
    db_.reset(odb::dbDatabase::create());
    buildDesign(db_.get());
    generator_ = std::make_shared<TileGenerator>(
        db_.get(), /*sta=*/nullptr, logger_.get());
    tcl_eval_
        = std::make_shared<TclEvaluator>(/*interp=*/nullptr, logger_.get());

    handle_ = startListener(
        std::make_shared<SessionAuth>(kToken, kTicket, kTicketTtl));
    generator_baseline_ = generator_.use_count();
    for (int i = 0; i < ioThreadCount(); ++i) {
      io_threads_.emplace_back([this] { ioc_->run(); });
    }
  }

  void TearDown() override
  {
    stopServing();
    generator_.reset();
    hook_.reset();
    // A detached init thread can outlive the test, as it outlives stop() in
    // the server; leave it what it may still touch.
    (void) ioc_.release();     // NOLINT(bugprone-unused-return-value)
    (void) db_.release();      // NOLINT(bugprone-unused-return-value)
    (void) logger_.release();  // NOLINT(bugprone-unused-return-value)
  }

  ListenerHandle startListener(std::shared_ptr<SessionAuth> auth)
  {
    return createAndRunListener(
        *ioc_,
        Tcp::endpoint{net::ip::address_v4::loopback(), 0},
        generator_,
        tcl_eval_,
        std::make_shared<TimingReport>(/*sta=*/nullptr),
        std::make_shared<ClockTreeReport>(/*sta=*/nullptr),
        logger_.get(),
        hook_.get(),
        /*max_in_flight=*/16,
        std::move(auth),
        limits());
  }

  // Runs before the generator exists; the default leaves the database empty.
  virtual void buildDesign(odb::dbDatabase* /*db*/) {}

  // The server's io threads.
  virtual int ioThreadCount() const { return 1; }

  virtual ConnectionLimits limits() const { return {}; }

  // What WebServer::stop() does to the io side, dropping the listener with its
  // handle as stop() does.  Safe to call twice.
  void stopServing()
  {
    if (io_threads_.empty()) {
      return;
    }
    ioc_->stop();
    for (std::thread& thread : io_threads_) {
      thread.join();
    }
    io_threads_.clear();
    if (handle_.shutdown) {
      handle_.shutdown();
      handle_.shutdown = nullptr;
    }
  }

  // False when nothing arrives in time, so a server that stops answering
  // fails the test instead of hanging it.
  static bool waitReadable(Tcp::socket& socket, const int timeout_ms = 5000)
  {
    pollfd pfd{};
    pfd.fd = socket.native_handle();
    pfd.events = POLLIN;
    return ::poll(&pfd, 1, timeout_ms) > 0;
  }

  Tcp::endpoint endpoint() const
  {
    return {net::ip::address_v4::loopback(), port()};
  }

  Tcp::socket connect()
  {
    Tcp::socket socket(*ioc_);
    socket.connect(endpoint());
    return socket;
  }

  Tcp::socket connectAndSend(const std::string& request)
  {
    Tcp::socket socket = connect();
    net::write(socket, net::buffer(request));
    return socket;
  }

  // True once the server closes; false if it is quiet for timeout_ms (with 0:
  // still open).  What it sends goes to `received`, when given.
  static bool closedByServer(Tcp::socket& socket,
                             const int timeout_ms = 5000,
                             std::string* received = nullptr)
  {
    while (waitReadable(socket, timeout_ms)) {
      char chunk[65536];
      boost::system::error_code ec;
      const std::size_t n = socket.read_some(net::buffer(chunk), ec);
      if (received != nullptr) {
        received->append(chunk, n);
      }
      if (ec) {
        return true;
      }
    }
    return false;
  }

  static std::string readUntilClosed(Tcp::socket& socket)
  {
    std::string received;
    closedByServer(socket, /*timeout_ms=*/5000, &received);
    return received;
  }

  // The status line and headers.  Read in chunks: a slow reader lets the init
  // thread finish first and hides the race ClientThatDropsTheSocket catches.
  static std::string readHead(Tcp::socket& socket)
  {
    std::string received;
    std::size_t end = std::string::npos;
    while ((end = received.find("\r\n\r\n")) == std::string::npos
           && received.size() < 4096) {
      if (!waitReadable(socket)) {
        ADD_FAILURE() << "no response within 5 s; got: " << received;
        return received;
      }
      char chunk[1024];
      boost::system::error_code ec;
      const std::size_t n = socket.read_some(net::buffer(chunk), ec);
      if (ec) {
        return received;
      }
      received.append(chunk, n);
    }
    return end == std::string::npos ? received : received.substr(0, end + 4);
  }

  // Send a raw request, read the response head, and close at once.
  std::string requestHead(const std::string& request)
  {
    Tcp::socket socket = connectAndSend(request);
    return readHead(socket);
  }

  std::string upgradeRequest(const std::string& query,
                             const std::string& origin = "") const
  {
    std::string request = "GET /ws" + query
                          + " HTTP/1.1\r\n"
                            "Host: localhost:"
                          + std::to_string(port())
                          + "\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                            "Sec-WebSocket-Version: 13\r\n";
    if (!origin.empty()) {
      request += "Origin: " + origin + "\r\n";
    }
    return request + "\r\n";
  }

  std::string upgradeAndDrop(const std::string& query,
                             const std::string& origin = "")
  {
    return requestHead(upgradeRequest(query, origin));
  }

  std::string httpGet(const std::string& target)
  {
    return requestHead(getRequest(target));
  }

  // The head and the body: the server closes after one response.
  std::string httpGetWhole(const std::string& target)
  {
    Tcp::socket socket = connectAndSend(getRequest(target));
    return readUntilClosed(socket);
  }

  std::string getRequest(const std::string& target,
                         const bool keep_alive = false) const
  {
    return "GET " + target
           + " HTTP/1.1\r\nHost: localhost:" + std::to_string(port()) + "\r\n"
           + (keep_alive ? "" : "Connection: close\r\n") + "\r\n";
  }

  uint16_t port() const { return handle_.port; }

  // Every server-side object of a connection holds a copy of generator_ and
  // drops its last one in the destructor, after the init thread is handled.
  bool waitForSessionsGone(std::chrono::milliseconds timeout)
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (generator_.use_count() > generator_baseline_) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
  }

  using WsClient = websocket::stream<Tcp::socket>;

  // One server frame; see serialize_response() in web.cpp.
  struct Frame
  {
    uint32_t id = 0;
    std::string payload;
  };

  // A WebSocket client past the handshake.  Its own io_context lets the reads
  // run under a deadline.
  WsClient connectWebSocket(net::io_context& client_ioc) const
  {
    WsClient ws(client_ioc);
    ws.next_layer().connect(
        Tcp::endpoint{net::ip::address_v4::loopback(), port()});
    ws.handshake("localhost:" + std::to_string(port()), withToken("/ws"));
    return ws;
  }

  // Hands frames to `on_frame` until it returns false.  False when that takes
  // more than five seconds, so a server that stops answering fails the test
  // instead of hanging it.
  static bool readFramesUntil(WsClient& ws,
                              net::io_context& client_ioc,
                              const std::function<bool(const Frame&)>& on_frame)
  {
    beast::flat_buffer buffer;
    bool done = false;
    std::function<void()> read_next;
    read_next = [&] {
      ws.async_read(buffer, [&](const beast::error_code& ec, std::size_t) {
        if (ec) {
          return;
        }
        const std::string bytes = beast::buffers_to_string(buffer.data());
        buffer.consume(buffer.size());
        Frame frame;
        if (bytes.size() >= 8) {
          uint32_t id_be = 0;
          std::memcpy(&id_be, bytes.data(), sizeof(id_be));
          frame.id = ntohl(id_be);
          frame.payload = bytes.substr(8);
        }
        if (!on_frame(frame)) {
          done = true;
          return;
        }
        read_next();
      });
    };
    read_next();
    client_ioc.restart();
    client_ioc.run_for(std::chrono::seconds(5));
    if (!done) {
      // The pending read must finish before `buffer` goes.
      beast::error_code ignored;
      ws.next_layer().close(ignored);
      client_ioc.restart();
      client_ioc.run();
    }
    return done;
  }

  std::unique_ptr<utl::Logger> logger_;
  std::unique_ptr<WebViewerHook> hook_;
  std::unique_ptr<net::io_context> ioc_;
  std::unique_ptr<odb::dbDatabase, void (*)(odb::dbDatabase*)> db_{
      nullptr,
      &odb::dbDatabase::destroy};
  std::shared_ptr<TileGenerator> generator_;
  std::int64_t generator_baseline_ = 0;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  ListenerHandle handle_;
  std::vector<std::thread> io_threads_;
};

// A block with no die area and no shapes: nothing to frame, so the render
// raises.
class DegenerateDesignFixture : public ListenerFixture
{
 protected:
  void buildDesign(odb::dbDatabase* db) override
  {
    odb::dbTech* tech = odb::dbTech::create(db, "tech");
    odb::dbBlock::create(odb::dbChip::create(db, tech), "top");
  }
};

// A die and nothing in it: enough for the image to render.
class DieOnlyDesignFixture : public ListenerFixture
{
 protected:
  void buildDesign(odb::dbDatabase* db) override
  {
    tst::makeBlock(db, tst::makeTech(db));
  }
};

// As many io threads as a small machine runs by default.
class MultiThreadListenerFixture : public ListenerFixture
{
 protected:
  int ioThreadCount() const override { return 4; }
};

// Lowers RLIMIT_NOFILE to the lowest free descriptor, so that no new one can be
// opened, until destroyed.
class NoNewDescriptors
{
 public:
  NoNewDescriptors()
  {
    if (getrlimit(RLIMIT_NOFILE, &saved_) != 0) {
      return;
    }
    const int probe = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (probe < 0) {
      return;
    }
    ::close(probe);
    rlimit lowered = saved_;
    lowered.rlim_cur = probe;
    active_ = setrlimit(RLIMIT_NOFILE, &lowered) == 0;
  }
  ~NoNewDescriptors()
  {
    if (active_) {
      setrlimit(RLIMIT_NOFILE, &saved_);
    }
  }
  NoNewDescriptors(const NoNewDescriptors&) = delete;
  NoNewDescriptors& operator=(const NoNewDescriptors&) = delete;

  bool active() const { return active_; }

 private:
  rlimit saved_{};
  bool active_ = false;
};

// The init thread can drop the last reference and so run ~WebSocketSession on
// itself.  Which thread does is a race; the loop makes it near certain.
TEST_F(ListenerFixture, ClientThatDropsTheSocketDoesNotAbortTheServer)
{
  constexpr int kConnections = 25;
  for (int i = 0; i < kConnections; ++i) {
    EXPECT_EQ(statusOf(upgradeAndDrop(withToken(""))), 101)
        << "connection " << i;
    ASSERT_TRUE(waitForSessionsGone(std::chrono::seconds(5)))
        << "connection " << i;
  }
}

// A refused handshake must not take the listener with it.
TEST_F(ListenerFixture, RefusedUpgradeLeavesTheListenerServing)
{
  EXPECT_EQ(statusOf(upgradeAndDrop("")), 401);
  EXPECT_EQ(statusOf(upgradeAndDrop(withToken(""))), 101);
  EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
}

// stop() deletes the hook while a session can still be alive, on its init
// thread or with a read pending; when it goes, it must not reach the hook.
TEST_F(ListenerFixture, SessionThatOutlivesItsHookLeavesItAlone)
{
  Tcp::socket client = connectAndSend(upgradeRequest(withToken("")));
  ASSERT_EQ(statusOf(readHead(client)), 101);
  ASSERT_TRUE(hook_->sessions().waitForClient(5, [] { return false; }));
  stopServing();
  hook_.reset();

  // Let the pending read fail, so the session goes now that its hook is gone.
  client.close();
  ioc_->restart();
  io_threads_.emplace_back([this] { ioc_->run(); });
  EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
}

// The launch ticket keeps the token off the browser's command line: it is
// redeemed once, for a redirect to the real token.
TEST_F(ListenerFixture, TicketRedirectsToTheTokenExactlyOnce)
{
  const std::string head = httpGet(std::string("/?ticket=") + kTicket);
  EXPECT_EQ(statusOf(head), 302) << head;
  EXPECT_NE(head.find(std::string("Location: /?token=") + kToken),
            std::string::npos)
      << head;

  // What `ps` saw is spent: presenting it again gets nothing, and the browser
  // that lost the race is told why.
  const std::string again = httpGetWhole(std::string("/?ticket=") + kTicket);
  EXPECT_EQ(statusOf(again), 401) << again;
  EXPECT_NE(again.find("already used"), std::string::npos) << again;
  // And the token it handed out works.
  EXPECT_EQ(statusOf(httpGet(withToken("/"))), 200);
}

// Deny by default: a route nobody listed is gated too.
TEST_F(ListenerFixture, OnlyThePageAmongTheAssetsNeedsTheToken)
{
  for (const char* target :
       {"/", "/index.html", "/download/image?type=entire", "/no-such-route"}) {
    EXPECT_EQ(statusOf(httpGet(target)), 401) << target;
  }
  EXPECT_EQ(statusOf(httpGet(withToken("/no-such-route"))), 404);
  EXPECT_EQ(statusOf(httpGet("/app.min.js")), 200);
  EXPECT_EQ(statusOf(httpGet("/THIRD_PARTY_LICENSES.txt")), 200);
}

// The viewer gives up only on this server's refusal, not on a proxy's 401.
TEST_F(ListenerFixture, UnauthorizedNamesTheTokenScheme)
{
  const std::string challenge = "WWW-Authenticate: OpenROAD-Token\r\n";
  const std::string page = httpGet("/");
  EXPECT_NE(page.find(challenge), std::string::npos) << page;
  const std::string upgrade = upgradeAndDrop("");
  EXPECT_NE(upgrade.find(challenge), std::string::npos) << upgrade;
}

// Every route out of textResponse(), refusals and the redirect included.
TEST_F(ListenerFixture, EveryAnswerCarriesTheSecurityHeaders)
{
  struct Answer
  {
    std::string what;
    std::string head;
    int status;
  };
  const Answer answers[] = {
      {.what = "page", .head = httpGet(withToken("/")), .status = 200},
      {.what = "asset", .head = httpGet("/app.min.js"), .status = 200},
      {
          .what = "no such route",
          .head = httpGet(withToken("/no-such-route")),
          .status = 404,
      },
      {.what = "page without the token", .head = httpGet("/"), .status = 401},
      {
          .what = "ticket",
          .head = httpGet(std::string("/?ticket=") + kTicket),
          .status = 302,
      },
      {
          .what = "upgrade without the token",
          .head = upgradeAndDrop(""),
          .status = 401,
      },
      {
          .what = "cross-origin upgrade",
          .head = upgradeAndDrop(withToken(""), "http://evil.example"),
          .status = 403,
      },
  };
  for (const Answer& answer : answers) {
    // The status shows the request reached the path it is meant to test.
    EXPECT_EQ(statusOf(answer.head), answer.status) << answer.what;
    expectSecurityHeaders(answer.head, answer.what);
  }
}

TEST_F(ListenerFixture, TicketDoesNotOpenTheWebSocket)
{
  // Only the page redeems a ticket; the socket that carries the Tcl
  // interpreter takes the token and nothing else.
  EXPECT_EQ(statusOf(upgradeAndDrop(std::string("?ticket=") + kTicket)), 401);
}

TEST_F(ListenerFixture, TicketDoesNotUnlockTheImageDownload)
{
  EXPECT_EQ(statusOf(httpGet(std::string("/download/image?ticket=") + kTicket)),
            401);
}

TEST_F(ListenerFixture, ImageDownloadWithoutADesignAnswers404)
{
  EXPECT_EQ(statusOf(httpGet(withToken("/download/image?type=entire"))), 404);
  EXPECT_EQ(statusOf(httpGet(withToken("/"))), 200);
}

// An escaping utl::Logger::error would drop the connection unanswered.  Like
// every other response, the 500 carries the security headers and no wildcard
// CORS header.
TEST_F(DegenerateDesignFixture, FailedRenderAnswers500AndKeepsServing)
{
  const std::string head = httpGet(withToken("/download/image?type=entire"));
  EXPECT_EQ(statusOf(head), 500);
  expectSecurityHeaders(head, "500");
  EXPECT_EQ(head.find("Access-Control-Allow-Origin"), std::string::npos)
      << head;
  EXPECT_EQ(statusOf(httpGet(withToken("/"))), 200);
}

// A vis that parseFromJson rejects, here {"stdcells":1}, falls back to the
// defaults instead of failing the request.
TEST_F(DieOnlyDesignFixture, WronglyTypedVisStillAnswers200)
{
  EXPECT_EQ(statusOf(httpGet(withToken("/download/image?type=entire"))), 200);
  EXPECT_EQ(statusOf(httpGet(withToken(
                "/download/image?type=entire&vis=%7B%22stdcells%22%3A1%7D"))),
            200);
}

// The die is (0,0)-(100000,100000).  A bbox is four fields making a rect that
// is not empty and no wider than odb::Rect's int dx(); one clear of the die,
// below and to the left or above and to the right, gets a background image.
TEST_F(DieOnlyDesignFixture, DownloadImageChecksTheBbox)
{
  const std::pair<const char*, int> cases[] = {
      {"0,0,10000,10000", 200},
      {"0,0,10000,10000,99", 400},
      {"-2000000000,-2000000000,2000000000,2000000000", 400},
      {"100,100,100,200", 400},
      {"-1000000000,-1000000000,1000000000,1000000000", 200},
      {"-400000,-400000,-300000,-300000", 200},
      {"300000,300000,400000,400000", 200},
  };
  for (const auto& [bbox, status] : cases) {
    EXPECT_EQ(statusOf(httpGet(withToken(
                  std::string("/download/image?type=visible&bbox=") + bbox))),
              status)
        << bbox;
  }
  EXPECT_EQ(statusOf(httpGet(withToken("/"))), 200);
}

TEST_F(ListenerFixture, RedirectKeepsTheViewerOptions)
{
  const std::string head
      = httpGet(std::string("/?mergetiles=0&ticket=") + kTicket);
  EXPECT_NE(
      head.find(std::string("Location: /?token=") + kToken + "&mergetiles=0"),
      std::string::npos)
      << head;
}

// A foreign page holding a leaked token could otherwise read the responses.
TEST_F(ListenerFixture, ResponsesCarryNoWildcardCorsHeader)
{
  for (const std::string& target : {withToken("/"), std::string("/")}) {
    const std::string head = httpGet(target);
    EXPECT_EQ(head.find("Access-Control-Allow-Origin"), std::string::npos)
        << head;
  }
}

TEST_F(ListenerFixture, CrossOriginUpgradeIsForbiddenEvenWithTheToken)
{
  EXPECT_EQ(statusOf(upgradeAndDrop(withToken(""), "http://evil.example")),
            403);
}

// Origin is judged first, so the log names the page that tried.
TEST_F(ListenerFixture, CrossOriginUpgradeWithoutTheTokenIsForbidden)
{
  EXPECT_EQ(statusOf(upgradeAndDrop("", "http://evil.example")), 403);
}

TEST_F(ListenerFixture, SameOriginUpgradeWithTheTokenIsAccepted)
{
  const std::string origin = "http://localhost:" + std::to_string(port());
  EXPECT_EQ(statusOf(upgradeAndDrop(withToken(""), origin)), 101);
  EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
}

// This process's descriptors for IPv4 sockets on local `port`.
std::vector<int> socketsOnPort(const uint16_t port)
{
  std::vector<int> fds;
  for (const auto& entry : std::filesystem::directory_iterator("/dev/fd")) {
    const int fd = std::stoi(entry.path().filename().string());
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0
        || address.ss_family != AF_INET) {
      continue;
    }
    sockaddr_in in{};
    std::memcpy(&in, &address, sizeof(in));
    if (ntohs(in.sin_port) == port) {
      fds.push_back(fd);
    }
  }
  return fds;
}

// A browser the viewer starts, or a Tcl `exec`, must not keep the port or a
// connection open.
TEST_F(ListenerFixture, ServerSocketsAreCloseOnExec)
{
  Tcp::socket client = connectAndSend(upgradeRequest(withToken("")));
  ASSERT_EQ(statusOf(readHead(client)), 101);
  const std::vector<int> fds = socketsOnPort(port());
  // The listener and the connection it accepted.
  ASSERT_EQ(fds.size(), 2u);
  for (const int fd : fds) {
    EXPECT_EQ(fcntl(fd, F_GETFD), FD_CLOEXEC) << fd;
  }
  client.close();
  EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
}

TEST_F(ListenerFixture, ListenerRefusesANullAuth)
{
  EXPECT_THROW(startListener(/*auth=*/nullptr), std::invalid_argument);
}

// Reads, writes and Beast's own operations on one connection run on several io
// threads; every frame must still arrive whole, and once.  Mainly a target for
// --config=tsan.
TEST_F(MultiThreadListenerFixture, ConcurrentRequestsAndPushesKeepEveryFrame)
{
  constexpr int kRequests = 200;
  constexpr int kPushes = 200;
  const std::string push = R"({"type":"test_push"})";
  // An empty directory keeps each list_dir answer small.
  const std::filesystem::path dir
      = std::filesystem::path(::testing::TempDir()) / "concurrent_list_dir";
  std::filesystem::create_directories(dir);

  net::io_context client_ioc;
  WsClient ws = connectWebSocket(client_ioc);
  ASSERT_TRUE(hook_->sessions().waitForClient(5, [] { return false; }));

  std::thread pusher([&] {
    for (int i = 0; i < kPushes; ++i) {
      hook_->sessions().broadcast(push);
    }
  });
  // Unlike the inline requests, list_dir is posted to the io threads.
  for (int id = 1; id <= kRequests; ++id) {
    ws.write(net::buffer(R"({"id":)" + std::to_string(id)
                         + R"(,"type":"list_dir","path":")" + dir.string()
                         + R"("})"));
  }
  pusher.join();

  std::vector<int> answers(kRequests + 1, 0);
  int answered = 0;
  int pushes = 0;
  const bool complete
      = readFramesUntil(ws, client_ioc, [&](const Frame& frame) {
          if (frame.id == 0) {
            pushes += frame.payload == push ? 1 : 0;
          } else if (frame.id <= kRequests) {
            answered += answers[frame.id]++ == 0 ? 1 : 0;
          } else {
            ADD_FAILURE() << "unknown id " << frame.id;
          }
          return answered < kRequests || pushes < kPushes;
        });
  EXPECT_TRUE(complete) << answered << " answers and " << pushes << " pushes";
  for (int id = 1; id <= kRequests; ++id) {
    EXPECT_EQ(answers[id], 1) << "id " << id;
  }
  ws.next_layer().close();
  EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
}

// A failed write must release every fence queued behind it; otherwise the
// shutdown notice in waitForStop() waits out its timeout.
TEST_F(ListenerFixture, WriteFailureReleasesTheFence)
{
  net::io_context client_ioc;
  WsClient ws = connectWebSocket(client_ioc);
  ASSERT_TRUE(hook_->sessions().waitForClient(5, [] { return false; }));

  // More than the loopback buffers hold while the client reads nothing, so a
  // write stays in flight.
  const std::string big(std::size_t{1} << 20, 'x');
  for (int i = 0; i < 32; ++i) {
    hook_->sessions().broadcast(big);
  }
  auto fence = std::async(std::launch::async, [this] {
    return hook_->sessions().broadcastAndWait(R"({"type":"fence"})",
                                              std::chrono::seconds(10));
  });
  // Lets the fence reach the session's queue before the reset.  Should it not,
  // the test passes without reaching the failed write.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  ws.next_layer().set_option(net::socket_base::linger(true, 0));
  ws.next_layer().close();

  ASSERT_EQ(fence.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_TRUE(fence.get());
  EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
}

// Out of descriptors, accept fails again at once: retrying straight away holds
// an io thread at 100% until one frees.
TEST_F(ListenerFixture, AcceptBacksOffWhenOutOfDescriptors)
{
  Tcp::socket client(*ioc_);
  client.open(Tcp::v4());
  {
    const NoNewDescriptors limit;
    ASSERT_TRUE(limit.active());
    // Needs no new descriptor here; the server's accept fails with EMFILE.
    client.connect(Tcp::endpoint{net::ip::address_v4::loopback(), port()});
    const std::clock_t start = std::clock();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double cpu_ms
        = 1000.0 * static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
    EXPECT_LT(cpu_ms, 100.0);
  }
  // With descriptors back, the connection that waited is served.
  net::write(client, net::buffer(getRequest("/")));
  EXPECT_NE(statusOf(readHead(client)), 0);
}

// One timeout short at a time: the deadline set before a write still holds
// for the read after it, and would hide a read that sets none.
class ShortRequestTimeoutFixture : public ListenerFixture
{
 protected:
  ConnectionLimits limits() const override
  {
    return {.request_timeout = std::chrono::milliseconds(200)};
  }
};

class ShortWriteTimeoutFixture : public ListenerFixture
{
 protected:
  ConnectionLimits limits() const override
  {
    return {.write_timeout = std::chrono::milliseconds(200)};
  }
};

// The token is checked only once a request is in, so without a timeout a
// client with no token could hold a connection for good.
TEST_F(ShortRequestTimeoutFixture, SilentClientIsDropped)
{
  Tcp::socket silent = connect();
  EXPECT_TRUE(closedByServer(silent));
  EXPECT_EQ(statusOf(httpGet(withToken("/"))), 200);
}

TEST_F(ShortRequestTimeoutFixture, HalfSentRequestIsDropped)
{
  Tcp::socket slow = connectAndSend("GET / HTTP/1.1\r\nHost: localhost\r\n");
  EXPECT_TRUE(closedByServer(slow));
}

TEST_F(ShortRequestTimeoutFixture, IdleKeepAliveIsDropped)
{
  Tcp::socket client = connectAndSend(
      getRequest(withToken("/no-such-route"), /*keep_alive=*/true));
  ASSERT_EQ(statusOf(readHead(client)), 404);
  EXPECT_TRUE(closedByServer(client));
}

// A client that stops reading must not keep the responses, and the
// connection, forever.
TEST_F(ShortWriteTimeoutFixture, StalledReaderIsDropped)
{
  // Pipelined, so the replies outgrow whatever the kernel buffers for a
  // reader that has stopped.
  constexpr std::size_t kRequests = 16;
  const EmbeddedAsset* bundle = findEmbeddedAsset("/app.min.js");
  ASSERT_NE(bundle, nullptr);
  std::string requests;
  for (std::size_t i = 0; i < kRequests; ++i) {
    requests += getRequest("/app.min.js", /*keep_alive=*/true);
  }
  Tcp::socket client(*ioc_);
  client.open(Tcp::v4());
  client.set_option(net::socket_base::receive_buffer_size(4096));
  client.connect(endpoint());
  net::write(client, net::buffer(requests));
  std::this_thread::sleep_for(3 * limits().write_timeout);

  // Without gzip in the request, each body goes out inflated.
  EXPECT_LT(readUntilClosed(client).size(), kRequests * bundle->original_size);
}

// The upgrade hands the socket on without the request timeout.
TEST_F(ShortRequestTimeoutFixture, UpgradedWebSocketOutlivesTheRequestTimeout)
{
  Tcp::socket client = connectAndSend(upgradeRequest(withToken("")));
  ASSERT_EQ(statusOf(readHead(client)), 101);
  std::this_thread::sleep_for(2 * limits().request_timeout);
  EXPECT_FALSE(closedByServer(client, /*timeout_ms=*/0));
}

class SmallCapFixture : public ListenerFixture
{
 protected:
  ConnectionLimits limits() const override { return {.max_connections = 3}; }

  // GET / until a place frees up, for up to two seconds.
  int statusOnceThereIsRoom()
  {
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    int status = 0;
    while ((status = statusOf(httpGet(withToken("/")))) != 200
           && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return status;
  }

  // `count` connections that send nothing.
  std::vector<Tcp::socket> hold(const int count)
  {
    std::vector<Tcp::socket> held;
    held.reserve(count);
    for (int i = 0; i < count; ++i) {
      held.push_back(connect());
    }
    return held;
  }

  bool nextIsRefused()
  {
    Tcp::socket socket = connect();
    return closedByServer(socket);
  }
};

// Each idle connection holds a descriptor; past the cap new ones are closed
// at once, before they can run the whole process out of them.
TEST_F(SmallCapFixture, ConnectionsPastTheCapAreClosed)
{
  std::vector<Tcp::socket> held = hold(3);
  EXPECT_TRUE(nextIsRefused());
  for (Tcp::socket& socket : held) {
    EXPECT_FALSE(closedByServer(socket, /*timeout_ms=*/0));
  }

  // A closed connection gives its place back.
  held.pop_back();
  EXPECT_EQ(statusOnceThereIsRoom(), 200);
}

// Keeps the script gate closed for its lifetime, as a running script does.
class ClosedGate
{
 public:
  explicit ClosedGate(ScriptGate& gate) : gate_(&gate) { gate_->close(); }
  ~ClosedGate() { gate_->open(); }
  ClosedGate(const ClosedGate&) = delete;
  ClosedGate& operator=(const ClosedGate&) = delete;

 private:
  ScriptGate* gate_;
};

// While a script runs, the init thread keeps a WebSocket session alive; once
// its client leaves, the place must still come back.
TEST_F(SmallCapFixture, WebSocketHoldsItsPlaceUntilTheClientLeaves)
{
  const ClosedGate gate(tcl_eval_->script_gate);
  Tcp::socket websocket = connectAndSend(upgradeRequest(withToken("")));
  ASSERT_EQ(statusOf(readHead(websocket)), 101);
  const std::vector<Tcp::socket> held = hold(2);
  EXPECT_TRUE(nextIsRefused());

  websocket.close();
  EXPECT_EQ(statusOnceThereIsRoom(), 200);
}

// The browser's side of the viewer protocol: JSON requests out; frames back of
// a big-endian id (0 for pushes), a type byte, 3 reserved bytes, the payload.
class ViewerClient
{
 public:
  explicit ViewerClient(const uint16_t port) : ws_(ioc_)
  {
    const std::string host = "localhost:" + std::to_string(port);
    beast::get_lowest_layer(ws_).connect(
        {net::ip::address_v4::loopback(), port});
    ws_.set_option(websocket::stream_base::decorator(
        [origin = "http://" + host](websocket::request_type& req) {
          req.set(beast::http::field::origin, origin);
        }));
    ws_.handshake(host, withToken("/ws"));
  }

  // The payload answering a request made of `fields`, a JSON object's
  // members other than the id.
  std::string request(const std::string& fields)
  {
    const uint32_t id = ++last_id_;
    ws_.write(
        net::buffer(R"({"id":)" + std::to_string(id) + "," + fields + "}"));
    while (std::optional<Frame> frame = read()) {
      if (frame->id == id) {
        EXPECT_NE(frame->type, WebSocketResponse::kError)
            << fields << ": " << frame->payload;
        return frame->payload;
      }
      pushes_.push_back(std::move(frame->payload));
    }
    ADD_FAILURE() << "no answer to " << fields;
    return {};
  }

  // False when no push containing `text` has come, nor comes within 5 s.
  bool waitForPush(const std::string_view text)
  {
    const auto has_text = [text](const std::string& payload) {
      return payload.find(text) != std::string::npos;
    };
    if (std::ranges::any_of(pushes_, has_text)) {
      return true;
    }
    while (std::optional<Frame> frame = read()) {
      pushes_.push_back(std::move(frame->payload));
      if (has_text(pushes_.back())) {
        return true;
      }
    }
    return false;
  }

 private:
  struct Frame
  {
    uint32_t id;
    uint8_t type;
    std::string payload;
  };

  // Nothing when no frame arrives within 5 s.
  std::optional<Frame> read()
  {
    beast::flat_buffer buffer;
    std::optional<beast::error_code> result;
    ws_.async_read(buffer, [&result](const beast::error_code ec, std::size_t) {
      result = ec;
    });
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(5));
    if (!result) {
      beast::get_lowest_layer(ws_).cancel();
      ioc_.restart();
      ioc_.run();
      return std::nullopt;
    }
    const std::string data = beast::buffers_to_string(buffer.data());
    if (*result || data.size() < 8) {
      return std::nullopt;
    }
    uint32_t id_be = 0;
    std::memcpy(&id_be, data.data(), sizeof(id_be));
    return Frame{
        .id = ntohl(id_be),
        .type = static_cast<uint8_t>(data[4]),
        .payload = data.substr(8),
    };
  }

  net::io_context ioc_;
  websocket::stream<Tcp::socket> ws_;
  uint32_t last_id_ = 0;
  std::vector<std::string> pushes_;
};

// Net "a" with a route guide over most of the die.
class GuidedNetFixture : public ListenerFixture
{
 protected:
  void buildDesign(odb::dbDatabase* db) override
  {
    odb::dbTech* tech = tst::makeTech(db);
    metal1_ = tst::makeLayerStack(tech, 1).metal(1);
    block_ = tst::makeBlock(db, tech, dieArea());
    addGuidedNet("a");
  }

  // The test's client is closed by now; a session left running is a thread
  // leak under TSan.
  void TearDown() override
  {
    EXPECT_TRUE(waitForSessionsGone(std::chrono::seconds(5)));
    ListenerFixture::TearDown();
  }

  odb::dbNet* addGuidedNet(const char* name)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    tst::addGuide(net, metal1_, odb::Rect(10000, 10000, 90000, 90000));
    return net;
  }

  // Destroys net "a" and creates "b", which takes its ID.
  void replaceAWithB()
  {
    const ClosedGate gate(tcl_eval_->script_gate);
    odb::dbNet* a = block_->findNet("a");
    const uint32_t id = a->getId();
    odb::dbNet::destroy(a);
    EXPECT_EQ(addGuidedNet("b")->getId(), id);
  }

  // Shows net "a" through each of `types` (by default both the route guides
  // and the focus), and returns the overlay tile with neither.
  std::string showNetA(ViewerClient& client,
                       const std::initializer_list<const char*> types
                       = {"set_route_guides", "set_focus_nets"})
  {
    EXPECT_TRUE(client.waitForPush(R"("type":"refresh")"));
    std::string blank = client.request(kOverlay);
    for (const char* type : types) {
      EXPECT_NE(client
                    .request(R"("type":")" + std::string(type)
                             + R"(","action":"add","net_name":"a")")
                    .find(R"("count":1)"),
                std::string::npos)
          << type;
    }
    EXPECT_NE(client.request(kOverlay), blank) << "the guide is drawn";
    return blank;
  }

  static odb::Rect dieArea() { return {0, 0, 100000, 100000}; }
  static constexpr const char* kOverlay
      = R"("type":"overlay_tile","z":0,"x":0,"y":0,"focused_nets_guides":true)";

  odb::dbBlock* block_ = nullptr;
  odb::dbTechLayer* metal1_ = nullptr;
};

// A net created after "a" is destroyed takes its ID; it is not "a".
TEST_F(GuidedNetFixture, RouteGuidesDoNotFollowAReusedId)
{
  ViewerClient client(port());
  const std::string blank = showNetA(client);
  replaceAWithB();
  EXPECT_EQ(client.request(kOverlay), blank);
}

// An undo recreates a destroyed net under its old name, here with a new ID;
// the route guides and the focus each find it again.
TEST_F(GuidedNetFixture, RouteGuidesFollowARecreatedNet)
{
  ViewerClient guides(port());
  ViewerClient focus(port());
  const std::string blank = showNetA(guides, {"set_route_guides"});
  showNetA(focus, {"set_focus_nets"});
  {
    const ClosedGate gate(tcl_eval_->script_gate);
    odb::dbNet* a = block_->findNet("a");
    const uint32_t old_id = a->getId();
    odb::dbNet::destroy(a);
    EXPECT_EQ(odb::dbNet::create(block_, "filler")->getId(), old_id);
    EXPECT_NE(addGuidedNet("a")->getId(), old_id);
  }
  EXPECT_NE(guides.request(kOverlay), blank);
  EXPECT_NE(focus.request(kOverlay), blank);
}

// `clear` rebuilds the block in place, with no destroy callback per object.
TEST_F(GuidedNetFixture, ClearedBlockInvalidatesTheSelection)
{
  ViewerClient client(port());
  const std::string blank = showNetA(client);
  const uint32_t id = block_->findNet("a")->getId();
  {
    const ClosedGate gate(tcl_eval_->script_gate);
    block_->clear();
    block_->setDieArea(dieArea());
  }
  EXPECT_EQ(client.request(kOverlay), blank) << "with no net left";
  {
    const ClosedGate gate(tcl_eval_->script_gate);
    EXPECT_EQ(addGuidedNet("b")->getId(), id);
  }
  EXPECT_EQ(client.request(kOverlay), blank);
  EXPECT_TRUE(client.waitForPush("selection_invalidated"));
}

// A chip with no block yet: a session that connects now watches no block.
class LateBlockFixture : public GuidedNetFixture
{
 protected:
  void buildDesign(odb::dbDatabase* db) override
  {
    odb::dbTech* tech = tst::makeTech(db);
    metal1_ = tst::makeLayerStack(tech, 1).metal(1);
    odb::dbChip::create(db, tech);
  }
};

TEST_F(LateBlockFixture, RouteGuidesOfABlockCreatedAfterConnecting)
{
  ViewerClient client(port());
  // The init thread is done: it has seen the chip without a block.
  ASSERT_TRUE(client.waitForPush(R"("type":"refresh")"));
  {
    const ClosedGate gate(tcl_eval_->script_gate);
    block_ = odb::dbBlock::create(db_->getChip(), "top");
    block_->setDieArea(dieArea());
    addGuidedNet("a");
    // The chiplet cache misses a block added to a chip it has already seen.
    generator_->eagerInit();
  }
  const std::string blank = showNetA(client);
  replaceAWithB();
  EXPECT_EQ(client.request(kOverlay), blank);
}

}  // namespace
}  // namespace web
