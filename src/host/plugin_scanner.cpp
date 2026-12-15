#include "host/plugin_scanner.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "util/json.hpp"

#if defined(DSP_WITH_VST3)
#include "host/vst3_processor.hpp"
#endif

extern char** environ;

namespace dspaes::host {

using util::Json;
namespace fs = std::filesystem;

namespace {

// Huella del plugin: si cambia (actualización, reinstalación), se vuelve a escanear.
std::string fingerprint(const std::string& path) {
  std::error_code ec;
  long long newest = 0, total = 0;
  int files = 0;
  auto visit = [&](const fs::path& p) {
    struct stat st {};
    if (stat(p.c_str(), &st) != 0) return;
    newest = std::max<long long>(newest, (long long)st.st_mtime);
    if (S_ISREG(st.st_mode)) {
      total += (long long)st.st_size;
      ++files;
    }
  };
  visit(path);
  if (fs::is_directory(path, ec)) {
    for (auto it = fs::recursive_directory_iterator(path, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (ec) break;
      if (it.depth() > 3) {
        it.disable_recursion_pending();
        continue;
      }
      visit(it->path());
      if (files > 2000) break;
    }
  }
  return std::to_string(newest) + ":" + std::to_string(total) + ":" + std::to_string(files);
}

struct Child {
  pid_t pid = -1;
  int fd = -1;
  std::string path;
  std::string out;
  std::chrono::steady_clock::time_point start;
};

bool start_child(const std::string& exe, const std::string& path, Child& c, std::string& error) {
  int fds[2];
  if (pipe(fds) != 0) {
    error = "pipe falló";
    return false;
  }
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  std::vector<char*> args = {const_cast<char*>(exe.c_str()), const_cast<char*>("--scan-vst3-child"),
                             const_cast<char*>(path.c_str()), nullptr};
  pid_t pid;
  const int r = posix_spawn(&pid, exe.c_str(), &fa, nullptr, args.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  if (r != 0) {
    close(fds[0]);
    error = std::string("no pude lanzar el escáner: ") + std::strerror(r);
    return false;
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
  c.pid = pid;
  c.fd = fds[0];
  c.path = path;
  c.out.clear();
  c.start = std::chrono::steady_clock::now();
  return true;
}

// Interpreta lo que imprimió el hijo y cómo terminó.
void finish_child(Child& c, int status, bool timed_out, double timeout_s, ScanReport& rep,
                  Json& cache_entry) {
  cache_entry = Json::object();
  cache_entry["fingerprint"] = fingerprint(c.path);
  std::string reason;
  if (timed_out) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "se colgó (más de %.0f s)", timeout_s);
    reason = buf;
  } else if (WIFSIGNALED(status)) {
    reason = "se cerró con un error (señal " + std::to_string(WTERMSIG(status)) + ")";
  } else {
    Json j;
    std::string err;
    const auto nl = c.out.find('\n');
    const std::string line = nl == std::string::npos ? c.out : c.out.substr(0, nl);
    if (!Json::parse(line, j, err)) {
      reason = WIFEXITED(status) && WEXITSTATUS(status) != 0
                   ? "terminó con código " + std::to_string(WEXITSTATUS(status))
                   : "respuesta inválida del escáner";
    } else if (j.has("error")) {
      reason = j.get("error").as_string();
    } else {
      Json classes = Json::array();
      for (const auto& k : j.get("classes").items()) {
        rep.plugins.push_back({c.path, k.get("cid").as_string(), k.get("name").as_string(),
                               k.get("vendor").as_string()});
        classes.push_back(k);
      }
      cache_entry["classes"] = classes;
      return;
    }
  }
  rep.failed.push_back({c.path, reason});
  cache_entry["error"] = reason;
}

}  // namespace

std::string self_executable_path(const char* argv0) {
#if defined(__APPLE__)
  char buf[PATH_MAX];
  uint32_t size = sizeof buf;
  if (_NSGetExecutablePath(buf, &size) == 0) {
    char real[PATH_MAX];
    if (realpath(buf, real)) return real;
    return buf;
  }
#else
  char buf[PATH_MAX];
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n > 0) {
    buf[n] = 0;
    return buf;
  }
#endif
  return argv0 ? argv0 : "";
}

std::string default_scan_cache_path() {
  const char* home = std::getenv("HOME");
  if (!home) return "";
#if defined(__APPLE__)
  return std::string(home) + "/Library/Caches/dsp-aes67/plugin-scan.json";
#else
  return std::string(home) + "/.cache/dsp-aes67/plugin-scan.json";
#endif
}

bool run_scan_child_if_requested(int argc, char** argv, int* exit_code) {
  if (argc < 3 || std::strcmp(argv[1], "--scan-vst3-child") != 0) return false;
  Json j = Json::object();
#if defined(DSP_WITH_VST3)
  std::vector<Vst3Info> found;
  std::string err;
  if (!scan_vst3_bundle(argv[2], found, err)) {
    j["error"] = err.empty() ? "no se pudo cargar" : err;
    *exit_code = 2;
  } else {
    Json arr = Json::array();
    for (const auto& f : found) {
      Json o = Json::object();
      o["cid"] = f.cid;
      o["name"] = f.name;
      o["vendor"] = f.vendor;
      arr.push_back(o);
    }
    j["classes"] = arr;
    *exit_code = 0;
  }
#else
  j["error"] = "compilado sin VST3";
  *exit_code = 2;
#endif
  const std::string s = j.dump() + "\n";
  (void)!write(STDOUT_FILENO, s.data(), s.size());
  // Salir sin destructores: algunos plugins se cuelgan o se caen al descargarse.
  std::fflush(stdout);
  _exit(*exit_code);
}

ScanReport scan_plugins(const ScanOptions& opt) {
  ScanReport rep;
#if defined(DSP_WITH_VST3)
  const auto bundles = list_vst3_bundles(opt.extra_dirs);

  Json cache = Json::object();
  if (!opt.cache_file.empty() && !opt.rescan) {
    std::ifstream f(opt.cache_file);
    std::stringstream ss;
    ss << f.rdbuf();
    std::string err;
    if (!Json::parse(ss.str(), cache, err) || cache.get("version").as_int() != 1) cache = Json::object();
  }
  Json new_cache = Json::object();
  new_cache["version"] = 1;
  Json& entries = new_cache["plugins"];
  entries = Json::object();

  std::vector<std::string> todo;
  for (const auto& b : bundles) {
    const Json& e = cache.get("plugins").get(b);
    if (!e.is_null() && e.get("fingerprint").as_string() == fingerprint(b)) {
      if (e.has("error")) {
        rep.failed.push_back({b, e.get("error").as_string() + " (en un escaneo anterior)"});
      } else {
        for (const auto& k : e.get("classes").items()) {
          rep.plugins.push_back(
              {b, k.get("cid").as_string(), k.get("name").as_string(), k.get("vendor").as_string()});
        }
      }
      entries[b] = e;
      ++rep.from_cache;
    } else {
      todo.push_back(b);
    }
  }

  // Varios hijos a la vez; cada uno con su tiempo límite.
  std::vector<Child> running;
  size_t next = 0;
  int done = 0;
  const int total = int(todo.size());
  const int par = std::max(1, opt.parallel);
  while (next < todo.size() || !running.empty()) {
    while (next < todo.size() && int(running.size()) < par) {
      Child c;
      std::string err;
      if (start_child(opt.self_exe, todo[next], c, err)) {
        running.push_back(std::move(c));
      } else {
        rep.failed.push_back({todo[next], err});
        ++done;
      }
      ++next;
    }
    if (running.empty()) break;
    std::vector<pollfd> fds;
    for (const auto& c : running) fds.push_back({c.fd, POLLIN, 0});
    poll(fds.data(), nfds_t(fds.size()), 100);
    for (size_t i = 0; i < running.size();) {
      Child& c = running[i];
      char buf[4096];
      ssize_t n;
      bool eof = false;
      while ((n = read(c.fd, buf, sizeof buf)) > 0) c.out.append(buf, size_t(n));
      if (n == 0) eof = true;
      const double elapsed =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - c.start).count();
      int status = 0;
      bool finished = false, timed_out = false;
      if (waitpid(c.pid, &status, WNOHANG) == c.pid) {
        finished = true;
        while ((n = read(c.fd, buf, sizeof buf)) > 0) c.out.append(buf, size_t(n));
      } else if (elapsed > opt.timeout_s) {
        kill(c.pid, SIGKILL);
        waitpid(c.pid, &status, 0);
        finished = timed_out = true;
      }
      (void)eof;
      if (!finished) {
        ++i;
        continue;
      }
      close(c.fd);
      Json entry;
      finish_child(c, status, timed_out, opt.timeout_s, rep, entry);
      entries[c.path] = entry;
      ++rep.scanned;
      ++done;
      if (opt.progress) opt.progress(c.path, done, total);
      running.erase(running.begin() + long(i));
    }
  }

  if (!opt.cache_file.empty()) {
    std::error_code ec;
    fs::create_directories(fs::path(opt.cache_file).parent_path(), ec);
    const std::string tmp = opt.cache_file + ".tmp";
    {
      std::ofstream f(tmp);
      f << new_cache.dump() << "\n";
    }
    std::rename(tmp.c_str(), opt.cache_file.c_str());
  }
#else
  (void)opt;
#endif
  return rep;
}

}  // namespace dspaes::host
