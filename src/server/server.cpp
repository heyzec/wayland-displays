#include "server/handlers/DefaultHandler.cpp"
#include "server/ipc.cpp"

#include "common/logger.hpp"
#include "common/paths.hpp"
#include "common/socket.hpp"
#include "outputs/outputs.hpp"

#include <optional>
#include <yaml-cpp/yaml.h>

#include <cctype>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using string = std::string;

std::optional<Config> config;
const char *config_path;

/* File descriptor of server socket */
int fd_server_sock;
/* File descriptor of client socket, if client IPC request not handled within in one loop */
int fd_client_sock;
/* File descriptor for signals */
int fd_signal;
/* File descriptor for inotify watching config */
int fd_config = -1;

/* Watch descriptor for inotify */
int wd = -1;

// Create vector of pollfd structures and named references to them in vector
std::vector<pollfd> all_pfds;
pollfd *pfd_ipc;
pollfd *pfd_wayland;
pollfd *pfd_signal;
pollfd *pfd_config;

// ============================================================
// Helper functions (avoid using global variables)
// ============================================================

static std::optional<Config> get_config(const char *config_path) {
  bool ok = std::filesystem::exists(config_path);
  if (!ok) {
    return std::nullopt;
  }

  YAML::Node node = YAML::LoadFile(config_path);
  try {
    Config config = node.as<Config>();
    return config;
  } catch (YAML::BadConversion &e) {
    log_warn("Error parsing config file: {}", e.what());
    return std::nullopt;
  }
}

int ipc_socket_create(const char *socket_path) {
  // Create a UNIX domain socket
  int fd_server_sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd_server_sock < 0) {
    log_critical("Error creating socket: {}", strerror(errno));
    exit(1);
  }

  // Set up the address structure
  struct sockaddr_un addr;
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

  // Bind the socket
  if (bind(fd_server_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    if (errno != EADDRINUSE) {
      log_critical("Error binding existing socket: {}", strerror(errno));
      close(fd_server_sock);
      exit(1);
    }

    // Socket exists; probe for live server
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe >= 0) {
      bool live = connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0;
      close(probe);
      if (live) {
        log_critical("Another instance is already running on {}", socket_path);
        close(fd_server_sock);
        exit(1);
      }
    }

    // Stale socket; remove and retry.
    remove(socket_path);
    if (bind(fd_server_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
      log_critical("Error binding socket after removing stale socket: {}", strerror(errno));
      close(fd_server_sock);
      exit(1);
    }
  }

  // Listen for connections
  if (listen(fd_server_sock, 5) < 0) {
    log_critical("Error listening on socket: {}", strerror(errno));
    close(fd_server_sock);
    exit(1);
  }

  return fd_server_sock;
}

void ipc_socket_destroy(int fd_server_sock, const char *socket_path) {
  close(fd_server_sock);
  unlink(socket_path);
}

int setup_signals() {
  // Ignore SIGUSR1, it is meant for GUI
  std::signal(SIGUSR1, SIG_IGN);

  // Block the signals we're interested in
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigprocmask(SIG_BLOCK, &mask, NULL);

  // Use signalfd to receive signals as file descriptor events
  int fd_signal = signalfd(-1, &mask, 0);
  if (fd_signal == -1) {
    log_critical("Error creating fd_signal: {}", strerror(errno));
    exit(1);
  }

  return fd_signal;
}

// ============================================================
// Stateful helper routines
// ============================================================

void reload_rewatch_config() {
  if (wd != -1) {
    // Remove previous watch
    inotify_rm_watch(fd_config, wd);
  }
  config = get_config(config_path);
  // Add new watch to the file
  // Note that need reload watch because editors that overwrite file will change file inode
  wd = inotify_add_watch(fd_config, config_path, IN_MODIFY);
  if (wd == -1) {
    log_warn("Error adding inotify watch: {}", strerror(errno));
  }
}

void server_init() {
  // IPC Socket
  string socket_path = get_socket_path();
  fd_server_sock = ipc_socket_create(socket_path.c_str());

  // Signals
  fd_signal = setup_signals();

  // Config file
  std::string config_path_s = get_config_path();
  if (std::filesystem::exists(config_path_s)) {
    config_path = strdup(config_path_s.c_str());
    fd_config = inotify_init();
    reload_rewatch_config();
  } else {
    log_warn("Config file not found at: {}", config_path_s);
  }

  // Wayland
  wlr_output_init(); // This needs to be after config file setup, since it will do a roundtrip,
                     // triggering handlers,
}

void server_deinit() {
  // Wayland
  wlr_output_deinit();

  // IPC Socket
  string socket_path = get_socket_path();
  ipc_socket_destroy(fd_server_sock, socket_path.c_str());
}

void reset_all_pfds() {
  all_pfds.clear();

  all_pfds.push_back({.fd = fd_server_sock, .events = POLLIN});
  pfd_ipc = &all_pfds.back();

  all_pfds.push_back({.fd = get_wl_display_fd(), .events = POLLIN});
  pfd_wayland = &all_pfds.back();

  all_pfds.push_back({.fd = fd_signal, .events = POLLIN});
  pfd_signal = &all_pfds.back();

  all_pfds.push_back({.fd = fd_config, .events = POLLIN});
  pfd_config = &all_pfds.back();
}

// ============================================================
// Handlers for events from the loop
// ============================================================

bool handle_socket(int client_sock) {
  YAML::Node request_node = socket_read(client_sock);
  IpcRequest request;
  try {
    request = request_node.as<IpcRequest>();
  } catch (const YAML::Exception &) {
    return true;
  }
  IpcResponse response = handle_ipc_request(request, config);
  YAML::Node response_node = YAML::Node(response);
  if (response_node.IsNull()) {
    return true;
  }

  socket_write(client_sock, response_node);
  return true;
}

void complete_socket(int client_sock) {
  YAML::Node node;
  socket_write(client_sock, node);
}

// ============================================================
// Meat of the code
// ============================================================

/* Filename of the binary a process is running, from /proc/<pid>/exe. Empty if unreadable. */
static string exe_filename(const std::filesystem::path &proc_dir) {
  std::error_code ec;
  string name = std::filesystem::read_symlink(proc_dir / "exe", ec).filename();
  if (ec) {
    return ""; // e.g. EACCES for other users' processes, ENOENT for kernel threads
  }
  // Binary replaced on disk while the process runs (e.g. rebuilt ./build/)
  const string deleted = " (deleted)";
  if (name.size() > deleted.size() &&
      name.compare(name.size() - deleted.size(), deleted.size(), deleted) == 0) {
    name.erase(name.size() - deleted.size());
  }
  return name;
}

/* Signal every other process running binary with same filename as ours. */
static void signal_all(int sig) {
  const string self_name = exe_filename("/proc/self");
  if (self_name.empty()) {
    log_warn("signal_all: cannot resolve /proc/self/exe");
    return;
  }
  const pid_t self_pid = getpid();

  std::error_code ec;
  for (auto &entry : std::filesystem::directory_iterator("/proc", ec)) {
    const string dir = entry.path().filename();
    if (dir.empty() || !std::isdigit(static_cast<unsigned char>(dir[0]))) {
      continue; // only PID directories
    }
    if (exe_filename(entry.path()) != self_name) {
      continue;
    }
    pid_t pid = std::stoi(dir);
    if (pid != self_pid) {
      kill(pid, sig);
    }
  }
}

static void refresh_displays(std::vector<DisplayInfo> displays_) {
  // Ignore parameter for now

  auto displays = get_head_infos();
  std::vector<DisplayConfig> *changes = DefaultHandler().handle_change(&displays, config);
  if (changes != nullptr) {
    // TODO: Sleep for a short time since there can be multiple DONE events, e.g.
    // another display outputs manager is setting heads too
    // But we need to retrieve the new serials too, else our request will be invalid.
    usleep(200);
    apply_configurations(*changes);
  }

  // TODO: Only signal after our changes are complete
  signal_all(SIGUSR1);
}

void server_loop() {
  while (1) {
    reset_all_pfds();

    prepare_dispatch_events();

    // Block with infinite timeout until event occurs
    int num_events = poll(all_pfds.data(), all_pfds.size(), -1);
    if (num_events < 0) {
      log_critical("Error polling for events: {}", strerror(errno));
      close(fd_server_sock);
      exit(1);
    }

    if (pfd_wayland->revents) {
      dispatch_events();
    } else {
      cancel_dispatch_events();
    }

    // TODO: This flow is incomplete
    if (fd_client_sock != 0) {
      complete_socket(fd_client_sock);
      close(fd_client_sock);
      fd_client_sock = 0;
    }

    if (pfd_ipc->revents) {
      // If false, another pending request not been resolved, don't accept this yet
      if (fd_client_sock == 0) {
        int client_sock = accept(fd_server_sock, nullptr, nullptr);
        if (client_sock < 0) {
          log_warn("Error accepting a connection", strerror(errno));
          continue;
        }
        bool completed = handle_socket(client_sock);
        if (completed) {
          close(client_sock);
        } else {
          fd_client_sock = client_sock;
        }
      }
    }

    if (pfd_signal->revents) {
      struct signalfd_siginfo si;
      read(fd_signal, &si, sizeof(si));
      if (si.ssi_signo == SIGINT) {
        log_info("Received SIGINT, terminating gracefully...");
        break;
      }
    }

    if (pfd_config->revents) {
      struct inotify_event ev;
      read(fd_config, &ev, sizeof(ev));
      log_info("Detected change in config, reloading...");
      reload_rewatch_config();
      refresh_displays(std::vector<DisplayInfo>());
    }
  }
}

/* Start the daemon */
void run_server() {
  // TODO: Rethink ordering
  attach_on_done(refresh_displays);

  // Setup
  server_init();

  // Handle events in a loop until signalled
  server_loop();

  // Release what resources we can
  server_deinit();
}
