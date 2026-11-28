// flexencoder.hpp - TEITOK multi-backend extractor (skeleton)
//
// This is an initial scaffold for a future replacement/refactor of
// tt-cwb-encode. The goal is to keep all XML/TEITOK-specific logic in a
// shared extractor and plug in backend-specific writers (CWB, xidx,
// ClickHouse, Manatee, PML-TQ, etc.).
//
// For now this only defines minimal structures and interfaces and is used
// by flexencoder.cpp for simple smoke tests. It does not change existing
// tt-cwb-encode behaviour.

#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

// Forward declarations from pugixml so we don't have to expose it here.
namespace pugi {
class xml_document;
class xml_node;
}

struct FlexConfig {
    std::string project_root;   // TEITOK project root
    std::string settings_path;  // tmp/cqpsettings.xml or Resources/settings.xml
    std::string searchfolder;   // e.g. "xmlfiles"; if not set on CLI, filled from cqp/@folder or @searchfolder
    /** True when `--searchfolder` was passed; prevents XML defaults from overriding. */
    bool searchfolder_from_cli{false};
    bool verbose{false};        // print progress (file/doc/tokens) when set
    /** Filled by FlexExtractor from /ttsettings/cqp/@wordfld (default form). Used by backends for surface string column. */
    std::string wordfld;

    // ------------------------------------------------------------------ dry-run
    /** True if --dry-run or --dry-run-output was given; empty dry_run_output means write JSON to stdout. */
    bool dry_run{false};
    /** Set when JSON is written to stdout so progress logs use stderr and do not mix with the report. */
    bool dry_run_use_stdout{false};
    std::string dry_run_output;
    std::size_t dry_run_max_docs{20};
    std::size_t dry_run_max_tokens{0};  // 0 = unlimited
    std::size_t dry_run_max_regions{0}; // 0 = unlimited

    // ---------------------------------------------------------- Pando JSONL v2
    // These are filled by FlexExtractor from the TEITOK cqpsettings.xml.
    std::vector<std::string> pando_jsonl2_positional;      // token fields (positional)
    /** Header `structural` list (flexdecoder fills from CWB .rng struct names). */
    std::vector<std::string> pando_jsonl2_structural;
    std::vector<std::string> pando_jsonl2_multivalue;     // optional (header-only)
    /** Optional separator per multivalue field key (default: ","). Keys include token attrs and region attrs like text_family. */
    std::unordered_map<std::string, std::string> pando_multivalue_separators;
    std::vector<std::string> pando_jsonl2_nested;        // struct types
    std::vector<std::string> pando_jsonl2_overlapping;   // struct types
    std::vector<std::string> pando_jsonl2_zerowidth;      // struct types
    /** --allow-ambiguous-names: build the Pando index even when a token attribute is named like a region
     *  attribute (cw_feats beside a structure cw); pando refuses such names otherwise. */
    bool pando_allow_ambiguous_names = false;
    /** Relation layers (name → declaration as in Pando's corpus.info: "pointer,label=rel,scope=doc",
     *  "equivalence,attr=coref"); a pointer layer's edges come as FlexRelation events. */
    std::map<std::string, std::string> pando_relations;
    std::string pando_jsonl2_default_within{"text"};
    bool pando_jsonl2_split_feats{false};

    /**
     * JSONL header `kv_pipe`: positional attribute names whose values are pipe-separated `Key=Val|…`
     * (Pando query semantics, e.g. feats/Number). Emitted for pando-index always when applicable — not CWB.
     * Independent of on-disk split indexes; see `pando_index_kv_pipe`.
     */
    std::vector<std::string> pando_jsonl2_kv_pipe;
    /** Numeric fields (`numeric="1"` on a pattributes item or an sattributes sub-item): token keys, and
     *  region attributes as Pando names them (`s_<attr>` for sentence-like regions, else `<struct>_<attr>`). */
    std::vector<std::string> pando_jsonl2_numeric;

    /**
     * Pass `--kv-pipe` to `pando-index` only to materialize per-key split index files for kv_pipe columns.
     * When false (e.g. `cqp/@no_kv_pipe`), JSONL still lists those columns in `pando_jsonl2_kv_pipe` so the
     * engine knows the field type without building the extra lexicons.
     */
    bool pando_index_kv_pipe{false};

    /** When true (default), TEITOK `--` placeholder tokens are emitted to Pando as `del` regions, not token rows. Set `cqp/@pando_del_tokens` to 0/false to keep legacy token rows. */
    bool pando_del_tokens{true};

    /**
     * When true, emit a single synthetic `s` region spanning all tokens if the XML had no `s`/`seg`.
     * Default false so Pando region output matches CWB (no extra sentence span).
     * Set `cqp/@pando_synthetic_sentence` to 1/true if pando-index needs sentence boundaries.
     */
    bool pando_synthetic_sentence{false};
    /**
     * `cqp/@pando_synthetic_sentence` absent: a document *with dependency heads* but no
     * sentence regions still gets one synthetic `s` (pando-index resolves heads and
     * stores trees per sentence; without any `s` the whole corpus is one sentence,
     * token ids collide across documents and no tree can be stored). Set the
     * attribute to 0 to turn this off as well.
     */
    bool pando_synthetic_sentence_auto{true};

    /**
     * CQP struct names for XML sentence spans: all <cqp><sattributes> items whose @level is `s` or `seg`.
     * Pando must treat these like `s` (token blocks + JSONL struct "s"); TEITOK often uses key=sentence, level=s.
     */
    std::vector<std::string> pando_sentence_struct_keys;

    /** If non-empty, append a completion summary (timestamps, counts) when encoding finishes. */
    std::string log_path;
    /** One id for this run, written into the xidx and the Pando index (flexencoder_build_id.hpp). */
    std::string build_id;

    /** Optional: CWB registry corpus id (e.g. flexdecoder sets from registry ID line). */
    std::string corpus_id;

    // ---------------------------------------------------------- CoNLL-U cleanup
    /**
     * Treat literal "_" as an empty/missing value for token attributes.
     * Useful for CoNLL-U imports where "_" is a placeholder for null.
     */
    bool conllu_underscore_as_empty{false};
    /**
     * Attribute keys that should keep literal "_" even when
     * conllu_underscore_as_empty=true (default keeps form/lemma literal-safe).
     */
    std::unordered_set<std::string> conllu_underscore_keep_keys{"form", "lemma", "word"};
};

struct FlexDocumentMeta {
    std::string doc_id;
    std::string path; // full path or relative; used as text @id in CWB
    std::map<std::string, std::string> metadata;
    // Set by extractor when calling end_document: tok_id -> corpus position (for .pos resolution)
    std::map<std::string, std::uint64_t> id_pos;
};

struct FlexToken {
    std::string doc_id;
    std::string tok_id;
    std::uint64_t global_pos{0};
    std::uint32_t doc_pos{0};
    std::uint32_t sent_pos{0};
    std::map<std::string, std::string> attrs; // form/lemma/pos/upos/...; `deps`: CoNLL-U DEPS (enhanced dependencies)
    std::uint64_t xml_start{0};  // byte offset in XML file for xidx
    std::uint64_t xml_end{0};
    /** TEITOK's deleted token: its word field is `--` from an attribute (@form="--", or the
     *  @wordfld / an attribute it inherits from), not from the text. A `--` written as the
     *  token's text is a real dash. Set by FlexExtractor (form_is_deleted). */
    bool deleted{false};
};

/** Whether a token is left out of the Pando index (and so of xidx, whose positions must be
 *  Pando's): TEITOK's empty-text placeholder, and deleted tokens (@form="--") when
 *  cfg.pando_del_tokens (Pando gets those as zero-width `del` regions instead). */
inline bool flextoken_left_out_of_index(const FlexToken& tok, const FlexConfig& cfg) {
    if (tok.tok_id == "w-empty") return true;
    return cfg.pando_del_tokens && tok.deleted;
}

struct FlexRegion {
    std::string doc_id;
    std::string id;        // @id if present
    std::string type;      // "s", "text", "name", ...
    std::uint64_t seq_id{0};
    std::uint64_t start_pos{0};   // global_pos (1-based) of the first token
    std::uint64_t end_pos{0};     // global_pos (1-based) of the last token
    /** An element with no tokens of its own (an `empty` sattribute without a token list), placed on the token
     *  before it: zero width, which backends without zero-width regions (CWB) leave out. */
    bool zero_width{false};
    std::map<std::string, std::string> attrs;
    std::uint64_t xml_start{0};
    std::uint64_t xml_end{0};
    /** Correctly punctuated sentence text (for sentence-level regions). Filled by extractor when nospace/join apply. */
    std::string fulltext;
};

/** A link between two tokens of a document (a discourse relation, an antecedent, ...), from `source` attached to
 *  `target` (as a dependent to its head), in a relation layer declared in cfg.pando_relations. Positions are
 *  global_pos (1-based). Backends that have no relation layers ignore it. */
struct FlexRelation {
    std::string doc_id;
    std::string layer;
    std::string label;
    std::uint64_t source_pos{0};
    std::uint64_t target_pos{0};
};

/**
 * Positions in the Pando index (1-based here, like global_pos): the tokens left out
 * (flextoken_left_out_of_index) take no position, so every later token moves up. Pando
 * numbers its tokens that way; region bounds and xidx keys must follow, or everything
 * after the first `--` token of the corpus is off (text regions spill into the next
 * document, XML fragments come from the wrong sentence).
 *
 * Feed a document's tokens in order (add_token), then map its regions (start_of / end_of).
 * Tokens arrive with ascending global_pos and a region only spans tokens of its own
 * document. Tokens outside every sentence of a document that has sentences are left out
 * too (flex_tokens_in_index): pando-index never gets them.
 */
class IndexPosMap {
public:
    void begin_document() {
        globals_.clear();
        base_ = next_;
    }
    /** The token's 1-based index position, 0 when it is left out. */
    std::uint64_t add_token(std::uint64_t global_pos, bool left_out) {
        if (left_out) return 0;
        globals_.push_back(global_pos);
        return ++next_;
    }
    /** Index position of the first indexed token at or after global position `g`. */
    std::uint64_t start_of(std::uint64_t g) const {
        return base_ + static_cast<std::uint64_t>(
            std::lower_bound(globals_.begin(), globals_.end(), g) - globals_.begin()) + 1;
    }
    /** Index position of the last indexed token at or before `g` (start_of(g) - 1 when
     *  `g` itself is left out: a region of left-out tokens only comes out zero-width). */
    std::uint64_t end_of(std::uint64_t g) const {
        return base_ + static_cast<std::uint64_t>(
            std::upper_bound(globals_.begin(), globals_.end(), g) - globals_.begin());
    }
    std::uint64_t indexed() const { return next_; }

private:
    std::vector<std::uint64_t> globals_;
    std::uint64_t base_{0};
    std::uint64_t next_{0};
};
/** A sentence span for Pando: `s` / `seg`, or a key listed in cfg.pando_sentence_struct_keys. */
inline bool flexregion_is_sentence_like(const FlexRegion& reg, const FlexConfig& cfg) {
    if (reg.type == "s" || reg.type == "seg") return true;
    for (const auto& k : cfg.pando_sentence_struct_keys)
        if (reg.type == k) return true;
    return false;
}

/** Which of a document's tokens (ascending `globals`, none of them left out) the Pando index
 *  gets: with sentence regions, those inside one (pando-index takes its sentences from them
 *  and the token stream is written sentence by sentence); without, all of them. */
inline std::vector<bool> flex_tokens_in_index(const std::vector<std::uint64_t>& globals,
                                              const std::vector<FlexRegion>& regions,
                                              const FlexConfig& cfg) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    for (const auto& r : regions)
        if (flexregion_is_sentence_like(r, cfg)) spans.emplace_back(r.start_pos, r.end_pos);
    std::vector<bool> in(globals.size(), spans.empty());
    if (spans.empty()) return in;
    std::sort(spans.begin(), spans.end());
    // spans sorted by start; a token is in when some span with start <= g reaches g
    std::uint64_t reach = 0;
    size_t k = 0;
    for (size_t i = 0; i < globals.size(); ++i) {
        const std::uint64_t g = globals[i];
        while (k < spans.size() && spans[k].first <= g) reach = std::max(reach, spans[k++].second);
        in[i] = k > 0 && reach >= g;
    }
    return in;
}

class IFlexBackendWriter {
public:
    virtual ~IFlexBackendWriter() = default;

    virtual void begin_corpus(const FlexConfig& cfg) = 0;
    virtual void begin_document(const FlexDocumentMeta& doc) = 0;
    virtual void add_token(const FlexToken& tok) = 0;
    virtual void add_region(const FlexRegion& reg) = 0;
    /** A relation of the current document (after its tokens); default: ignored (backends without relation layers). */
    virtual void add_relation(const FlexRelation& rel) { (void)rel; }
    virtual void end_document(const FlexDocumentMeta& doc) = 0;
    virtual void end_corpus() = 0;
    /** After end_corpus(): non-empty when this backend's output is unusable (flexencoder then exits 1). */
    virtual std::string failure() const { return {}; }
};

class FlexExtractor {
public:
    explicit FlexExtractor(const FlexConfig& cfg);
    ~FlexExtractor();

    // Run extraction over all XML files under cfg.searchfolder.
    // This mirrors tt-cwb-encode's traversal and emits high-level
    // token/region events to backend writers. At this stage only tokens
    // and basic <text> regions are emitted; later iterations will carry
    // over full sattribute/xidx handling.
    void run(std::vector<std::unique_ptr<IFlexBackendWriter>>& writers);

    // Scan a sample of TEITOK XML to report observed token/region attribute keys
    // and whether those keys are declared in cqpsettings.xml.
    void run_dry_run();

private:
    // Configuration / settings
    FlexConfig cfg_;
    std::string tok_xpath_{"//tok"};
    std::string toktype_{"mtd"};
    std::string wordfld_{"form"};
    bool withemptytext_{false};
    std::vector<std::string> annotation_types_;
    /** 0=default (space between tokens), 1=remove space not in nodes, 2=join@right, 3=join@left. From xmlfile/nospace or document. */
    int nospace_{0};

    // Parsed ttsettings XML (Resources/settings.xml or tmp/cqpsettings.xml)
    std::unique_ptr<pugi::xml_document> xmlsettings_;

    // pattributes definition from settings.xml
    struct PAttribute {
        /** Indexed / corpus attribute name (CQP column, tok.attrs key). */
        std::string key;
        std::string xpath;
        std::string type;
        bool multivalue{false};
        /** Pando only (`<item pando_multisep="-"/>`): the separator of the values in the XML; also makes the attribute multivalue. */
        std::string multisep;
        /** Optional: XML attribute name on the token node. From `<item value="..."/>`. Empty = same as `key`. */
        std::string xml_attr;
        /**
         * Optional Pando-oriented token semantics: comma-separated tags (e.g. `kv_pipe`, `multivalue`, `combined`).
         * When empty, legacy `<item multivalue="..."/>` / `kv_pipe="..."` still apply (CWB-compatible).
         */
        std::string fieldtype;
        /** Legacy: `<item kv_pipe="..."/>` — see apply_pando_kv_pipe_settings(). */
        bool has_kv_pipe_attr{false};
        bool kv_pipe{false};
        /** `<item numeric="1"/>`: Pando compares < <= > >= as numbers when both sides are numbers. */
        bool numeric{false};
    };
    struct SAttrItem {
        std::string key;
        std::string xpath;   // XPath to get value (in doc or in external node)
        std::string external; // XPath on context node yielding "file#id" or "#id" for lookup
        std::string exfile; // Optional default external XML file when external yields only "id" or "#id"
        bool multivalue{false};
        /** `numeric="1"`: Pando compares < <= > >= as numbers when both sides are numbers. */
        bool numeric{false};
        /** Sub-item @type: "form" → use calc_form (inherit chain) on the region element. */
        std::string value_type;
        /** @values: "multi" → concatenate multiple XPath matches (tt-cwb-encode). */
        std::string values_mode;
        std::string multisep;
        /** @xml: "raw" | "normalize" — serialize matched node XML; strip tags unless raw. */
        std::string xml_mode;
    };
    struct SAttribute {
        std::string key;     // e.g. "text", "seg"
        std::string level;   // XML element name, e.g. "text", "seg"
        std::string toklist; // attribute for explicit span, e.g. "sameAs"
        std::vector<SAttrItem> attrs;
        bool empty_{false};  // true for "null" nodes like <pause/> (type=empty in settings)

        // Pando JSONL v2 structure-mode flags
        bool nested_{false};
        bool overlapping_{false};
        bool zerowidth_{false};

        /** When non-empty: XML attribute name for logical region id shared across fragments (corpid merge). */
        std::string corpid_attr_;
    };
    std::vector<PAttribute> pattrs_;
    std::vector<SAttribute> sattrs_;

    /** Token field inherit chain from xmlfile pattributes (and builtin form→pform). Used by calc_form. */
    std::map<std::string, std::string> inherit_;
    /** Keys listed under //xmlfile//pattributes//item (TEITOK display / inherit metadata). */
    std::unordered_set<std::string> xmlfile_pattr_keys_;
    /** Subset of xmlfile pattributes items that have an inherit= attribute. */
    std::unordered_set<std::string> xmlfile_pattr_inherit_keys_;

    /** If set, skip XML files where this XPath matches no nodes (cqp/@restriction). */
    std::string cqp_restriction_xpath_;

    void load_settings();
    void load_inherit();
    void load_pattributes();
    void load_sattributes();
    /** Sets cfg_.pando_index_kv_pipe from cqp + pattributes (feats default, no_kv_pipe opt-out). */
    void apply_pando_kv_pipe_settings();

    // externals_ptr: optional cache of loaded external XML docs (key = path); caller owns and reuses across files
    void treat_file(const std::filesystem::path& path,
                    std::uint64_t& global_pos,
                    std::vector<std::unique_ptr<IFlexBackendWriter>>& writers,
                    void* externals_ptr = nullptr,
                    void* dry_run_state = nullptr);

    std::string calc_form(const pugi::xml_node& node, const std::string& fld) const;
    /** Whether `fld` (through its inherit chain) is `--` from an attribute: TEITOK's deleted
     *  token. The text (pform) can hold a real `--`. */
    bool form_is_deleted(const pugi::xml_node& node, const std::string& fld) const;

    /** Resolve one structural attribute value (tt-cwb-encode semantics: xpath, external, type=form, values=multi, xml=). */
    std::string eval_sattr_item(
        pugi::xml_document& doc,
        const pugi::xml_node& context_node,
        const SAttrItem& item,
        std::map<std::string, std::unique_ptr<pugi::xml_document>>& externals,
        const std::string& project_root,
        bool text_level
    ) const;
};

