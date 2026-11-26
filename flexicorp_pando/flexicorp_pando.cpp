// flexicorp_pando.cpp — C API implementation
//
// Wraps the Pando C++ API (pando::Corpus, run_single_query)
// behind a C ABI for PHP FFI consumption.
//
// JSON output matches the flexicorp CLI envelope so flexicorp.php
// can consume it without any normalization shim.

#include "flexicorp_pando.h"

#include "corpus/corpus.h"
#include "api/query_json.h"
#include "api/server_api.h"
#include "query/dialect/dialect.h"
#include "core/build_info.h"
#include "core/json_utils.h"
#include "flexicorp_json.h"
#include "adapter_build_info.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#include <utility>
// ── Internal context ─────────────────────────────────────────────────────

struct flexicorp_pando_ctx {
    pando::Corpus corpus;
    // TEITOK path (flexicorp_pando_query with "; command"): its own session
    pando::ProgramSession program_session;
    std::mutex program_mu;  // only ProgramSession (mutable); Corpus reads are concurrent-safe
    std::string index_dir;
    std::string xidx_project_root;
    std::string last_error;
    std::mutex error_mu;    // last_error is written by concurrent calls
    // The pando-server API in-process (routes, background totals, /run session):
    // pando::ServerApi, the same code pando-server runs. Declared after `corpus`,
    // so it is destroyed first (cancels and joins its background counts).
    std::unique_ptr<pando::ServerApi> server;

    void set_error(std::string msg) {
        std::lock_guard<std::mutex> lock(error_mu);
        last_error = std::move(msg);
    }
};

// Global last-error for failures during open() (before a ctx exists).
static std::string g_last_error;

// ── Helpers ──────────────────────────────────────────────────────────────

static char* to_c_str(const std::string& s) {
    char* buf = static_cast<char*>(std::malloc(s.size() + 1));
    if (buf) {
        std::memcpy(buf, s.data(), s.size());
        buf[s.size()] = '\0';
    }
    return buf;
}

// Build a JSON error response in flexicorp envelope shape.
static char* error_json(const std::string& msg) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"success\": false,\n";
    out << "  \"done\": {\n";
    out << "    \"backend\": \"pando\",\n";
    out << "    \"operation\": \"query\",\n";
    out << "    \"result\": null,\n";
    out << "    \"warnings\": [],\n";
    out << "    \"errors\": [" << pando::jstr(msg) << "]\n";
    out << "  }\n";
    out << "}\n";
    return to_c_str(out.str());
}

// Parse a comma-separated attribute list into a vector.
static std::vector<std::string> parse_attrs(const char* attrs) {
    std::vector<std::string> result;
    if (!attrs || !*attrs) return result;
    std::istringstream ss(attrs);
    std::string part;
    while (std::getline(ss, part, ',')) {
        // Trim whitespace.
        size_t start = part.find_first_not_of(" \t");
        size_t end   = part.find_last_not_of(" \t");
        if (start != std::string::npos)
            result.push_back(part.substr(start, end - start + 1));
    }
    return result;
}

// ── API implementation ───────────────────────────────────────────────────

extern "C" {

int flexicorp_pando_api_version(void) {
    return 6;
}

static flexicorp_pando_ctx_t* open_ctx(const char* project_root, const char* index_dir,
                                       pando::ServerConfig cfg) {
    g_last_error.clear();

    std::string dir;
    if (index_dir && *index_dir) {
        dir = index_dir;
    } else if (project_root && *project_root) {
        dir = std::string(project_root) + "/pando";
    } else {
        g_last_error = "flexicorp_pando_open: neither project_root nor index_dir provided";
        return nullptr;
    }

    auto ctx = std::make_unique<flexicorp_pando_ctx>();
    ctx->index_dir = dir;
    if (project_root && *project_root) {
        ctx->xidx_project_root = std::string(project_root);
    }

    try {
        // user overlays kept with the index (<dir>/overlays/<layer>/), unless "overlays": "none"
        ctx->corpus.open(dir, cfg.preload, pando::server_overlay_dirs(dir, cfg, &cfg.overlays_skipped));
        if (cfg.extra_server_fields.empty())
            cfg.extra_server_fields = "\"embedded_in\": \"flexicorp_pando\"";
        ctx->server = std::make_unique<pando::ServerApi>(ctx->corpus, std::move(cfg));
    } catch (const std::exception& e) {
        g_last_error = std::string("Failed to open corpus at ") + dir + ": " + e.what();
        return nullptr;
    } catch (...) {
        g_last_error = std::string("Failed to open corpus at ") + dir + ": unknown error";
        return nullptr;
    }

    return ctx.release();
}

flexicorp_pando_ctx_t* flexicorp_pando_open(
    const char* project_root,
    const char* index_dir,
    int preload
) {
    pando::ServerConfig cfg;
    cfg.preload = preload != 0;
    return open_ctx(project_root, index_dir, std::move(cfg));
}

flexicorp_pando_ctx_t* flexicorp_pando_open_opts(
    const char* project_root,
    const char* index_dir,
    const char* options_json
) {
    try {
        pando::ServerConfig cfg = pando::parse_server_options(options_json ? options_json : "");
        return open_ctx(project_root, index_dir, std::move(cfg));
    } catch (const std::exception& e) {
        g_last_error = std::string("flexicorp_pando_open_opts: ") + e.what();
        return nullptr;
    }
}

void flexicorp_pando_close(flexicorp_pando_ctx_t* ctx) {
    delete ctx;
}

namespace {

// An aligned query (`within s_tuid having …`, Manatee's `A within de: B`): its page without counting every hit, and
// its total from a sample (QueryExecutor::sampled_total), exact when the sample holds every hit. False for any
// other query (the caller counts as before).
bool aligned_page(const pando::Corpus& corpus, const pando::Program& prog, const char* query,
                  const pando::QueryOptions& opts, pando::MatchSet& ms, double& elapsed, bool& estimated) {
    if (prog.empty() || !prog[0].has_query) return false;
    pando::QueryExecutor probe(corpus);
    pando::TokenQuery lazy;
    try {
        if (!probe.lazy_aligned_query(prog[0].query, lazy)) return false;
    } catch (const std::exception&) {
        return false;   // a shape the lazy rewrite refuses: the query reports it as it runs
    }
    pando::QueryOptions page = opts;
    page.total = false;
    auto single = pando::run_single_query(corpus, query, page);
    ms = std::move(single.first);
    elapsed = single.second;
    if (ms.total_exact) return true;   // the page held every hit
    const auto t0 = std::chrono::high_resolution_clock::now();
    bool exact = false;
    const size_t n = probe.sampled_total(lazy, &exact);
    elapsed += std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0).count();
    ms.total_count = exact ? n : std::max(n, opts.offset + ms.matches.size() + 1);   // more follow the page
    ms.total_exact = exact;
    estimated = !exact;
    return true;
}

}  // namespace

char* flexicorp_pando_query(
    flexicorp_pando_ctx_t* ctx,
    const char* query,
    int offset,
    int limit,
    int max_total,
    int context,
    const char* attrs
) {
    return flexicorp_pando_query_in(ctx, query, nullptr, offset, limit, max_total, context, attrs);
}

char* flexicorp_pando_query_in(
    flexicorp_pando_ctx_t* ctx,
    const char* query,
    const char* language,
    int offset,
    int limit,
    int max_total,
    int context,
    const char* attrs
) {
    if (!ctx) return error_json("null context handle");
    if (!query || !*query) return error_json("empty query");

    ctx->set_error("");

    // the query's language, as pando's dialect ("" = pando CQL); no prefix in the query text: the
    // language is named here (FQS takes a prefix off before it reaches pando)
    std::string dialect;
    if (language && *language) {
        dialect = pando::normalize_dialect(language);
        if (dialect.empty()) return error_json(std::string("unknown query language: ") + language);
        if (dialect == "native") dialect.clear();
    }

    pando::QueryOptions opts;
    opts.offset    = static_cast<size_t>(std::max(0, offset));
    opts.limit     = static_cast<size_t>(std::max(1, limit));
    opts.max_total = static_cast<size_t>(std::max(0, max_total));
    opts.context   = std::max(0, context);
    opts.total     = true;  // always compute total for TEITOK pagination
    // Keep CWB-compatible semantics: quoted strings with regex metacharacters
    // are interpreted as whole-token regex unless strict mode is explicitly requested.
    opts.strict_quoted_strings = false;
    opts.attrs     = parse_attrs(attrs);
    opts.dialect   = dialect;
    std::string context_scope = "s";
    if (const char* env_scope = std::getenv("FLEXICORP_PANDO_CONTEXT_SCOPE")) {
        std::string s(env_scope);
        if (!s.empty()) context_scope = s;
    }
    std::string fragment_env;
    if (const char* fe = std::getenv("FLEXICORP_FRAGMENT_CONTEXT_SCOPE")) {
        fragment_env = fe;
    }
    flexicorp_pando::PandoFragmentEmitPolicy frag_emit = flexicorp_pando::resolve_pando_fragment_emit_policy(
        context_scope, ctx->xidx_project_root, fragment_env, true, ctx->index_dir);

    try {
        const std::string qstr(query);
        // Program commands (e.g. "; freq by lemma;") are ignored by run_single_query,
        // so dispatch those via the full program API to get native table output.
        //
        // Aligned "with ... ::" should run through run_single_query + to_flexicorp_json,
        // which now serializes MatchSet.parallel_matches as result.pairs.
        const bool has_program_commands = (qstr.find(';') != std::string::npos);
        if (has_program_commands) {
            pando::ProgramOptions popts;
            popts.limit = opts.limit;
            popts.offset = opts.offset;
            popts.max_total = opts.max_total;
            popts.context = opts.context;
            popts.total = true;
            popts.group_limit = 1000;
            popts.attrs = opts.attrs;
            popts.strict_quoted_strings = false;
            popts.dialect = dialect;
            // CLI fallback transport for collocation ProgramOptions (daemon JSON path
            // already sets these directly on ProgramOptions).
            auto env_to_int = [](const char* key, int defv) -> int {
                const char* raw = std::getenv(key);
                if (!raw || !*raw) return defv;
                char* endp = nullptr;
                long v = std::strtol(raw, &endp, 10);
                if (endp == raw) return defv;
                return static_cast<int>(v);
            };
            const int coll_left = env_to_int("FLEXICORP_PANDO_COLL_LEFT", -1);
            const int coll_right = env_to_int("FLEXICORP_PANDO_COLL_RIGHT", -1);
            const int coll_min_freq = env_to_int("FLEXICORP_PANDO_COLL_MIN_FREQ", -1);
            const int coll_max_items = env_to_int("FLEXICORP_PANDO_COLL_MAX_ITEMS", -1);
            const int coll_stoplist = env_to_int("FLEXICORP_PANDO_COLL_STOPLIST", -1);
            if (coll_left >= 0) popts.coll_left = coll_left;
            if (coll_right >= 0) popts.coll_right = coll_right;
            if (coll_min_freq >= 0) popts.coll_min_freq = static_cast<size_t>(coll_min_freq);
            if (coll_max_items >= 1) popts.coll_max_items = static_cast<size_t>(coll_max_items);
            if (coll_stoplist >= 0) popts.coll_stoplist = static_cast<size_t>(coll_stoplist);
            if (const char* cm = std::getenv("FLEXICORP_PANDO_COLL_MEASURES")) {
                std::string measures(cm);
                if (!measures.empty()) {
                    popts.coll_measures.clear();
                    size_t pos = 0;
                    while (pos <= measures.size()) {
                        size_t comma = measures.find(',', pos);
                        std::string part = (comma == std::string::npos)
                            ? measures.substr(pos)
                            : measures.substr(pos, comma - pos);
                        size_t s = part.find_first_not_of(" \t\r\n");
                        size_t e = part.find_last_not_of(" \t\r\n");
                        if (s != std::string::npos && e != std::string::npos) {
                            popts.coll_measures.push_back(part.substr(s, e - s + 1));
                        }
                        if (comma == std::string::npos) break;
                        pos = comma + 1;
                    }
                }
            }
            std::string json;
            {
                std::lock_guard<std::mutex> lock(ctx->program_mu);
                json = pando::run_program_json(ctx->corpus, ctx->program_session, qstr, popts);
            }
            return to_c_str(flexicorp_pando::wrap_program_json_as_flexicorp_response(json, "query"));
        } else {
            // in the query's own language: the query tokens (groups, highlighting) are the ones it names
            pando::Program prog = dialect.empty()
                ? pando::Parser(qstr).parse()
                : pando::parse_in_dialect(qstr, dialect, pando::ParserOptions{false}, &ctx->corpus);
            const bool is_parallel_query = (!prog.empty() && prog[0].has_query && prog[0].is_parallel);
            pando::TokenQuery parsed_query = (is_parallel_query || !dialect.empty())
                ? (!prog.empty() && prog[0].has_query ? prog[0].query : pando::TokenQuery{})
                : flexicorp_pando::parse_query_for_groups(query);
            pando::MatchSet ms;
            double elapsed = 0.0;
            bool total_estimated = false;
            if (is_parallel_query) {
                pando::QueryExecutor executor(ctx->corpus);
                const size_t max_m = (opts.max_total > 0)
                    ? opts.max_total
                    : (opts.offset + opts.limit);
                const bool count_t = opts.total;
                auto t0 = std::chrono::high_resolution_clock::now();
                ms = executor.execute_parallel(prog[0].query, prog[0].target_query, max_m, count_t);
                auto t1 = std::chrono::high_resolution_clock::now();
                elapsed = std::chrono::duration<double, std::milli>(t1 - t0).count();
            } else if (!aligned_page(ctx->corpus, prog, query, opts, ms, elapsed, total_estimated)) {
                auto single = pando::run_single_query(ctx->corpus, query, opts);
                ms = std::move(single.first);
                elapsed = single.second;
            }
            std::string json = flexicorp_pando::to_flexicorp_json(
                ctx->corpus,
                query,
                ms,
                opts,
                elapsed,
                parsed_query,
                ctx->index_dir,
                frag_emit.context_scope,
                ctx->xidx_project_root,
                frag_emit.include_xidx_fragment,
                &frag_emit,
                total_estimated);
            return to_c_str(json);
        }
    } catch (const std::exception& e) {
        ctx->set_error(e.what());
        return error_json(e.what());
    } catch (...) {
        ctx->set_error("unknown error");
        return error_json("unknown error");
    }
}

char* flexicorp_pando_info(flexicorp_pando_ctx_t* ctx) {
    if (!ctx) return error_json("null context handle");

    ctx->set_error("");

    try {
        using namespace pando;
        std::ostringstream out;
        out << "{\n";
        out << "  \"success\": true,\n";
        out << "  \"done\": {\n";
        out << "    \"backend\": \"pando\",\n";
        out << "    \"operation\": \"info\",\n";
        out << "    \"result\": {\n";
        out << "      \"size\": " << ctx->corpus.size() << ",\n";
        out << "      \"has_deps\": " << (ctx->corpus.has_deps() ? "true" : "false") << ",\n";
        out << "      \"attributes\": [";
        const auto& names = ctx->corpus.attr_names();
        for (size_t i = 0; i < names.size(); ++i) {
            if (i > 0) out << ", ";
            out << jstr(names[i]);
        }
        out << "]\n";
        out << "    },\n";
        out << "    \"warnings\": [],\n";
        out << "    \"errors\": []\n";
        out << "  }\n";
        out << "}\n";
        return to_c_str(out.str());
    } catch (const std::exception& e) {
        ctx->set_error(e.what());
        return error_json(e.what());
    } catch (...) {
        ctx->set_error("unknown error");
        return error_json("unknown error");
    }
}

const char* flexicorp_pando_last_error(flexicorp_pando_ctx_t* ctx) {
    if (ctx) return ctx->last_error.c_str();
    return g_last_error.c_str();
}

void flexicorp_pando_free(void* p) {
    std::free(p);
}

char* flexicorp_pando_request(
    flexicorp_pando_ctx_t* ctx,
    const char* method,
    const char* path,
    const char* query,
    const char* body,
    int* out_status
) {
    if (out_status) *out_status = 500;
    if (!ctx || !ctx->server) {
        g_last_error = "null context handle";
        return nullptr;
    }
    if (!method || !*method || !path || !*path) {
        ctx->set_error("method and path are required");
        return nullptr;
    }
    try {
        // the query string may also come inside the path ("/status?job=…")
        std::string p(path);
        std::string qs = query ? query : "";
        if (qs.empty()) {
            const size_t q = p.find('?');
            if (q != std::string::npos) {
                qs = p.substr(q + 1);
                p.resize(q);
            }
        }
        pando::ServerResponse r = ctx->server->handle(method, p, pando::parse_query_string(qs),
                                                      body ? std::string(body) : std::string());
        if (out_status) *out_status = r.status;
        return to_c_str(r.body);
    } catch (const std::exception& e) {   // handle() does not throw; allocation might
        ctx->set_error(e.what());
        return to_c_str(std::string("{\"ok\":false,\"error\":") + pando::jstr(e.what()) + "}\n");
    } catch (...) {
        ctx->set_error("unknown error");
        return to_c_str(std::string("{\"ok\":false,\"error\":\"unknown error\"}\n"));
    }
}

char* flexicorp_pando_xidx_fragments(
    flexicorp_pando_ctx_t* ctx,
    const char* project_root_arg,
    const long long* spans,
    size_t n,
    const char* context_scope,
    int context
) {
    if (!ctx) {
        g_last_error = "null context handle";
        return nullptr;
    }
    try {
        std::string fragment_env;
        if (const char* fe = std::getenv("FLEXICORP_FRAGMENT_CONTEXT_SCOPE")) fragment_env = fe;
        const std::string project_root = (project_root_arg && *project_root_arg) ? std::string(project_root_arg)
            : !ctx->xidx_project_root.empty() ? ctx->xidx_project_root
            : flexicorp_pando::derive_project_root(ctx->index_dir);
        const flexicorp_pando::PandoFragmentEmitPolicy pol = flexicorp_pando::resolve_pando_fragment_emit_policy(
            context_scope ? std::string(context_scope) : std::string(), project_root, fragment_env, true, ctx->index_dir);
        const int64_t csize = static_cast<int64_t>(ctx->corpus.size());
        const int kw = std::max(0, context);
        std::string out = "{\"ok\": true, \"fragments\": [";
        for (size_t i = 0; i < n; ++i) {
            if (i) out += ", ";
            const int64_t start = spans ? static_cast<int64_t>(spans[2 * i]) : -1;
            const int64_t end = spans ? static_cast<int64_t>(spans[2 * i + 1]) : -1;
            std::string doc_id, frag;
            int64_t lo = -1, hi = -1;
            if (pol.use_kwic_token_xml_span) {
                lo = std::max<int64_t>(0, start - kw);
                hi = csize > 0 ? std::min<int64_t>(csize - 1, end + kw) : end;
            }
            if (start < 0 || end < start || !pol.include_xidx_fragment
                || !flexicorp_pando::xidx_lookup_fragment(ctx->index_dir, project_root, start, end,
                                                          pol.context_scope, doc_id, frag, lo, hi)
                || frag.empty()) {
                out += "null";
                continue;
            }
            frag = flexicorp_pando::sanitize_xml_fragment_edges(frag);
            out += "{\"doc_id\": " + (doc_id.empty() ? std::string("null") : pando::jstr(doc_id))
                 + ", \"fragment\": " + pando::jstr(frag) + "}";
        }
        out += "], \"context_scope\": " + pando::jstr(pol.context_scope) + "}\n";
        return to_c_str(out);
    } catch (const std::exception& e) {
        ctx->set_error(e.what());
        return nullptr;
    } catch (...) {
        ctx->set_error("unknown error");
        return nullptr;
    }
}

size_t flexicorp_pando_busy(flexicorp_pando_ctx_t* ctx) {
    try {
        return (ctx && ctx->server) ? ctx->server->busy() : 0;
    } catch (...) {
        return 1;
    }
}

double flexicorp_pando_idle_seconds(flexicorp_pando_ctx_t* ctx) {
    return (ctx && ctx->server) ? ctx->server->idle_seconds() : 0.0;
}

const char* flexicorp_pando_build_string(void) {
    static const std::string s = pando::build_string();
    return s.c_str();
}

const char* flexicorp_pando_build_json(void) {
    static const std::string s = [] {
        std::string f = "[";
        const auto& feats = pando::ServerApi::features();
        for (size_t i = 0; i < feats.size(); ++i) f += std::string(i ? ", " : "") + "\"" + feats[i] + "\"";
        f += "]";
        return "{" + pando::build_json_fields() + ", \"build_string\": " + pando::jstr(pando::build_string())
               + ", \"adapter_api_version\": " + std::to_string(flexicorp_pando_api_version())
               + ", \"adapter\": {\"version\": " + pando::jstr(FLEXICORP_PANDO_VERSION)
               + ", \"build\": " + pando::jstr(FLEXICORP_PANDO_DESCRIBE) + ", \"commit\": "
               + pando::jstr(FLEXICORP_PANDO_COMMIT) + "}, \"features\": " + f + "}";
    }();
    return s.c_str();
}

} // extern "C"
