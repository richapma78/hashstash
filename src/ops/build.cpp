#include "ops/build.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "core/util.h"

namespace hs {

std::string own_text(const Def& d) {
  std::string t;
  for (auto& p : d.parts)
    if (p.type == Part::Text) t += p.text;
  return t;
}

    std::string own_text(const Store& s, const Def& d) {
      std::string text;
      for (auto& part : d.parts) {
        if (part.type == Part::Text) text += part.text;
        else if (part.type == Part::Frag) text += load_frag(s,part.hash).text;
      }
      return text;
    }

static bool already_analyzed(Store& s, const Hash& h) {
  Stmt st(s.db(), "SELECT 1 FROM analyzed WHERE hash = ?");
  st.bind(1, h);
  return st.step();
}

// The statements that record analyses, prepared once for as many as are written.
class AnalysisRecorder {
 public:
  explicit AnalysisRecorder(Store& s)
      : info_(s.db(),
              "INSERT OR REPLACE INTO def_info(hash, lang, kind, name, lines, signature, doc) "
              "VALUES (?, ?, ?, ?, ?, ?, ?)"),
        ref_(s.db(), "INSERT INTO def_ref(hash, name, kind, line) VALUES (?, ?, 'call', ?)"),
        imp_(s.db(), "INSERT INTO def_import(hash, module, name, alias, level) VALUES (?, ?, ?, ?, ?)"),
        done_(s.db(), "INSERT OR IGNORE INTO analyzed(hash) VALUES (?)") {}
  void record(const Hash& h, const Analysis& a, const Def* d) {
    if (d) {
      info_.bind(1, h).bind(2, d->lang).bind(3, d->kind).bind(4, d->name)
          .bind(5, (long long)d->lines).bind(6, a.signature).bind(7, a.doc).run();
      info_.reset();
    }
    for (auto& c : a.calls) {
      ref_.bind(1, h).bind(2, c.name).bind(3, (long long)c.line).run();
      ref_.reset();
    }
    for (auto& i : a.imports) {
      imp_.bind(1, h).bind(2, i.module).bind(3, i.name).bind(4, i.alias).bind(5, (long long)i.level).run();
      imp_.reset();
    }
    done_.bind(1, h).run();
    done_.reset();
  }

 private:
  Stmt info_, ref_, imp_, done_;
};

static void record_analysis(Store& s, const Hash& h, const Analysis& a, const Def* d) {
  AnalysisRecorder(s).record(h, a, d);
}

std::vector<Part> build_parts(Store& s, const Language& lang, std::string_view src,
                              const std::vector<Chunk>& chunks, size_t begin, size_t end) {
  std::vector<Part> parts;
  size_t pos = begin;
  auto text = [&](size_t a, size_t b) {
    if (b <= a) return;
    if (!parts.empty() && parts.back().type == Part::Text) parts.back().text += src.substr(a, b - a);
    else parts.push_back(Part{Part::Text, std::string(src.substr(a, b - a)), {}});
  };
  for (auto& c : chunks) {
    text(pos, c.begin);
    parts.push_back(Part{Part::Def, {}, build_def(s, lang, src, c)});
    pos = c.end;
  }
  text(pos, end);
  return parts;
}

Hash build_def(Store& s, const Language& lang, std::string_view src, const Chunk& c) {
  Def d;
  d.lang = lang.name();
  d.kind = c.kind;
  d.name = c.name;
  d.parts = build_parts(s, lang, src, c.children, c.begin, c.end);
  return finish_def(s, lang, std::move(d));
}

Hash finish_def(Store& s, const Language& lang, Def d) {
  std::string own = own_text(s,d);
  Analysis a = lang.analyze(own);
  d.norm = a.norm;
  d.lines = 0;  // non-blank lines: what a reviewer actually reads
  for (auto& l : split_lines(own))
    if (!trim(l).empty()) ++d.lines;
  Hash h = put_def(s, d);
  if (!already_analyzed(s, h)) record_analysis(s, h, a, &d);
  return h;
}

void ensure_analyzed(Store& s, const Hash& def_hash, const Def& d) {
  if (already_analyzed(s, def_hash)) return;
  const Language* lang = language_by_name(d.lang);
  if (!lang) return;
  record_analysis(s, def_hash, lang->analyze(own_text(s,d)), &d);
}

void analyze_all(Store& s, const std::vector<AnalysisWork>& work) {
  struct Job {
    const AnalysisWork* w;
    const Language* lang;
    std::string text;
    Analysis a;
  };
  AnalysisRecorder recorder(s);
  Stmt seen(s.db(), "SELECT 1 FROM analyzed WHERE hash = ?");
  std::unordered_set<Hash> queued;
  const size_t cores = std::max(1u, std::thread::hardware_concurrency());
  // A slice at a time, so the texts and their analyses of a large project are
  // never all in memory at once.
  const size_t slice = 4096;
  for (size_t from = 0; from < work.size(); from += slice) {
    std::vector<Job> jobs;
    for (size_t i = from; i < std::min(work.size(), from + slice); ++i) {
      const AnalysisWork& w = work[i];
      if (!queued.insert(w.hash).second) continue;
      seen.bind(1, w.hash);
      bool done = seen.step();
      seen.reset();
      if (done) continue;
      const Language* lang = language_by_name(w.def ? w.def->lang : w.file->lang);
      if (!lang) continue;
      std::string text;
      if (w.def) text = own_text(s, *w.def);
      else
        for (auto& p : w.file->parts)
          if (p.type == Part::Text) text += p.text;
      jobs.push_back(Job{&w, lang, std::move(text), {}});
    }
    // Each analysis parses with a parser of its own: nothing is shared.
    std::atomic<size_t> next{0};
    std::exception_ptr failed;
    std::mutex failed_mu;
    auto run = [&] {
      try {
        for (size_t i; (i = next.fetch_add(1)) < jobs.size();) jobs[i].a = jobs[i].lang->analyze(jobs[i].text);
      } catch (...) {
        std::lock_guard<std::mutex> g(failed_mu);
        if (!failed) failed = std::current_exception();
        next = jobs.size();
      }
    };
    std::vector<std::thread> pool;
    for (size_t t = 1; t < std::min(cores, (jobs.size() + 63) / 64); ++t) pool.emplace_back(run);
    run();
    for (auto& t : pool) t.join();
    if (failed) std::rethrow_exception(failed);
    for (auto& j : jobs) recorder.record(j.w->hash, j.a, j.w->def);
  }
}

void analyze_file(Store& s, const Hash& file_hash, const FileTrail& f) {
  if (already_analyzed(s, file_hash)) return;
  const Language* lang = language_by_name(f.lang);
  if (!lang) return;
  std::string glue;
  for (auto& p : f.parts)
    if (p.type == Part::Text) glue += p.text;
  record_analysis(s, file_hash, lang->analyze(glue), nullptr);
}

FileEntry store_file_unless_same(Store& s, const std::string& path, const std::string& bytes,
                                 const FileEntry* current, bool resplit) {
  if (current && !resplit) {
    try {
      if (render_entry(s, *current) == bytes) return *current;
    } catch (const std::exception&) {
      // Not renderable here (content deleted on purpose): stored anew below.
    }
  }
  return store_file(s, path, bytes);
}

FileEntry store_file(Store& s, const std::string& path, const std::string& bytes) {
  const Language* lang = language_for_path(path);
  if (!lang || !is_utf8(bytes)) return FileEntry{"blob", s.put("blob", bytes)};
  FileTrail f;
  f.lang = lang->name();
  f.parts = build_parts(s, *lang, bytes, lang->split(bytes), 0, bytes.size());
  Hash h = put_file(s, f);
  analyze_file(s, h, f);
  return FileEntry{"file", h};
}

}  // namespace hs
