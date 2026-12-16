#include "app/latency_scan.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include "app/app_config.hpp"
#include "mixer/mixer.hpp"

extern char** environ;

namespace dspaes::app {

using util::Json;

namespace {

Json entry_json(const mixer::CatalogEntry& e) {
  Json o = Json::object();
  o["id"] = e.id;
  o["name"] = e.name;
  o["maker"] = e.maker;
  o["format"] = e.format;
  Json v = Json::array();
  for (const auto& x : e.variants) v.push_back(x);
  o["variants"] = v;
  return o;
}

mixer::CatalogEntry entry_from(const Json& o) {
  mixer::CatalogEntry e;
  e.id = o.get("id").as_string();
  e.name = o.get("name").as_string();
  e.maker = o.get("maker").as_string();
  e.format = o.get("format").as_string();
  for (const auto& v : o.get("variants").items()) e.variants.push_back(v.as_string());
  return e;
}

// Un proceso medidor: recibe un plugin por línea en stdin y contesta una línea por stdout.
struct Child {
  pid_t pid = -1;
  int in = -1, out = -1;
  std::string buf;
};

bool spawn_child(const LatencyScanOptions& opt, Child& c) {
  int to_child[2], from_child[2];
  if (pipe(to_child) != 0) return false;
  if (pipe(from_child) != 0) {
    close(to_child[0]);
    close(to_child[1]);
    return false;
  }
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, to_child[0], STDIN_FILENO);
  posix_spawn_file_actions_adddup2(&fa, from_child[1], STDOUT_FILENO);
  posix_spawn_file_actions_addclose(&fa, to_child[1]);
  posix_spawn_file_actions_addclose(&fa, from_child[0]);
  posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  const std::string rate = std::to_string(opt.sample_rate), frames = std::to_string(opt.max_frames);
  std::vector<char*> args = {const_cast<char*>(opt.self_exe.c_str()), const_cast<char*>("--latency-child"),
                             const_cast<char*>(rate.c_str()), const_cast<char*>(frames.c_str()), nullptr};
  pid_t pid;
  const int r = posix_spawn(&pid, opt.self_exe.c_str(), &fa, nullptr, args.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  close(to_child[0]);
  close(from_child[1]);
  if (r != 0) {
    close(to_child[1]);
    close(from_child[0]);
    return false;
  }
  fcntl(from_child[0], F_SETFL, fcntl(from_child[0], F_GETFL, 0) | O_NONBLOCK);
  c.pid = pid;
  c.in = to_child[1];
  c.out = from_child[0];
  c.buf.clear();
  return true;
}

void kill_child(Child& c) {
  if (c.pid > 0) {
    kill(c.pid, SIGKILL);
    int st;
    waitpid(c.pid, &st, 0);
  }
  if (c.in >= 0) close(c.in);
  if (c.out >= 0) close(c.out);
  c = Child{};
}

// Manda un plugin y espera la respuesta (o el tiempo límite). Devuelve el resultado.
Json ask(Child& c, const mixer::CatalogEntry& e, double timeout_s, bool& child_dead) {
  child_dead = false;
  const std::string line = entry_json(e).dump() + "\n";
  if (write(c.in, line.data(), line.size()) != ssize_t(line.size())) {
    child_dead = true;
    Json r = Json::object();
    r["error"] = "el medidor se cerró";
    return r;
  }
  const auto start = std::chrono::steady_clock::now();
  for (;;) {
    const auto nl = c.buf.find('\n');
    if (nl != std::string::npos) {
      const std::string l = c.buf.substr(0, nl);
      c.buf.erase(0, nl + 1);
      Json j;
      std::string err;
      if (Json::parse(l, j, err)) return j;
      Json r = Json::object();
      r["error"] = "respuesta inválida";
      return r;
    }
    const double left = timeout_s - std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (left <= 0) {
      child_dead = true;
      Json r = Json::object();
      char b[64];
      std::snprintf(b, sizeof b, "se colgó (más de %.0f s)", timeout_s);
      r["error"] = b;
      return r;
    }
    pollfd p{c.out, POLLIN, 0};
    poll(&p, 1, int(std::min(left, 0.2) * 1000) + 1);
    char b[4096];
    ssize_t n;
    while ((n = read(c.out, b, sizeof b)) > 0) c.buf.append(b, size_t(n));
    if (n == 0) {  // el hijo terminó: el plugin lo tiró abajo
      int st = 0;
      waitpid(c.pid, &st, 0);
      c.pid = -1;
      child_dead = true;
      Json r = Json::object();
      r["error"] = WIFSIGNALED(st) ? "se cerró con un error (señal " + std::to_string(WTERMSIG(st)) + ")"
                                   : "el plugin cerró el medidor";
      return r;
    }
  }
}

}  // namespace

Json measure_latencies(const std::vector<mixer::CatalogEntry>& entries, const LatencyScanOptions& opt,
                       const std::function<bool(const mixer::CatalogEntry&, Json&)>& measure_here) {
  Json out = Json::object();
  std::mutex mu;
  std::vector<const mixer::CatalogEntry*> remote;
  int done = 0;
  const int total = int(entries.size());
  for (const auto& e : entries) {
    Json r;
    if (measure_here && measure_here(e, r)) {
      out[e.id] = r;
      ++done;
    } else {
      remote.push_back(&e);
    }
  }
  if (opt.progress) opt.progress(done, total);
  std::atomic<size_t> next{0};
  auto worker = [&] {
    Child c;
    int asked = 0;
    for (;;) {
      // Los plugins medidos no se descargan (algunos se cuelgan al hacerlo): cada tanto se
      // arranca un medidor nuevo para no acumular memoria.
      if (c.pid > 0 && asked >= 40) {
        close(c.in);
        c.in = -1;
        kill_child(c);
        asked = 0;
      }
      if (opt.cancel && opt.cancel->load()) break;
      const size_t i = next++;
      if (i >= remote.size()) break;
      if (c.pid < 0 && !spawn_child(opt, c)) {
        std::lock_guard<std::mutex> lk(mu);
        Json r = Json::object();
        r["error"] = "no pude lanzar el medidor";
        out[remote[i]->id] = r;
        continue;
      }
      bool dead = false;
      Json r = ask(c, *remote[i], opt.timeout_s, dead);
      ++asked;
      if (dead) {
        kill_child(c);
        asked = 0;
      }
      std::lock_guard<std::mutex> lk(mu);
      out[remote[i]->id] = r;
      ++done;
      if (opt.progress) opt.progress(done, total);
    }
    if (c.pid > 0) {
      close(c.in);  // el hijo termina al cerrarse stdin
      c.in = -1;
      kill_child(c);
    }
  };
  std::vector<std::thread> th;
  for (int k = 0; k < std::max(1, opt.parallel); ++k) th.emplace_back(worker);
  for (auto& t : th) t.join();
  return out;
}

bool run_latency_child_if_requested(int argc, char** argv, int* exit_code) {
  if (argc < 4 || std::strcmp(argv[1], "--latency-child") != 0) return false;
  const double rate = std::atof(argv[2]);
  const uint32_t frames = uint32_t(std::atoi(argv[3]));
  std::string line;
  char b[65536];
  std::string pending;
  for (;;) {
    const ssize_t n = read(STDIN_FILENO, b, sizeof b);
    if (n <= 0) break;
    pending.append(b, size_t(n));
    size_t nl;
    while ((nl = pending.find('\n')) != std::string::npos) {
      line = pending.substr(0, nl);
      pending.erase(0, nl + 1);
      Json req, res = Json::object();
      std::string err;
      if (!Json::parse(line, req, err)) continue;
      const auto e = entry_from(req);
      res["id"] = e.id;
      // Mono, como se carga en un canal recién creado.
      auto p = mixer::default_factory(e, 1, err);
      if (!p) {
        res["error"] = err.empty() ? "no se pudo cargar" : err;
      } else if (!p->prepare(rate, frames, 1, err)) {
        res["error"] = err.empty() ? "no se pudo preparar" : err;
      } else {
        res["samples"] = int(p->latency_samples());
      }
      // No se destruye: algunos plugins se cuelgan al descargarse. Se liberan al salir.
      p.release();
      const std::string s = res.dump() + "\n";
      (void)!write(STDOUT_FILENO, s.data(), s.size());
    }
  }
  *exit_code = 0;
  std::fflush(stdout);
  _exit(0);
}

std::string default_latency_path() { return support_dir() + "/latencies.json"; }

bool load_latencies(const std::string& path, Json& out) {
  std::ifstream f(path);
  if (!f) return false;
  std::stringstream ss;
  ss << f.rdbuf();
  std::string err;
  return Json::parse(ss.str(), out, err) && out.get("plugins").is_object();
}

bool save_latencies(const std::string& path, const Json& data) {
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp);
    if (!f) return false;
    f << data.dump() << "\n";
  }
  return std::rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace dspaes::app
