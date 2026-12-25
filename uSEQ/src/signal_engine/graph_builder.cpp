#include "graph_builder.h"
#include "compiler_pipeline.h"
#include "output_names.h"
#include "../modulisp/lisp/symbol_intern.h"
#include <cstring>
#include <cstdio>
#include <cmath>
#include <algorithm>

namespace sig {

// ── Static symbol cache ─────────────────────────────────────────────────────

GraphBuilder::Symbols GraphBuilder::sym = {};
bool GraphBuilder::symbols_initialized = false;
OperatorDeclaration GraphBuilder::operator_declarations[MAX_OPERATOR_DECLARATIONS] = {};
uint16_t GraphBuilder::operator_declaration_count = 0;

// ── Form dispatch table statics ─────────────────────────────────────────────

GraphBuilder::FormEntry GraphBuilder::form_table[FORM_TABLE_CAPACITY] = {};
uint16_t GraphBuilder::form_table_count = 0;
bool GraphBuilder::form_table_sorted = false;

// Keyword options are single-assignment within one form. Last-value-wins
// would make source meaning depend on parser order and can hide duplicated
// editor payload fields, so every keyword parser uses this common guard.
template <size_t N>
static bool remember_keyword_once(SymbolID keyword, SymbolID (&seen)[N],
                                  uint8_t& seen_count) {
    for (uint8_t i = 0; i < seen_count; ++i) {
        if (seen[i] == keyword) return false;
    }
    if (seen_count >= N) return false;
    seen[seen_count++] = keyword;
    return true;
}

void GraphBuilder::init_symbols() {
    if (symbols_initialized) return;
    auto& si = SymbolIntern::getInstance();
    #define SYM(f, s, c) sym.f = si.intern(s);
    #include "symbols.def"
    #undef SYM

    operator_declaration_count = 0;
    #define SYM(f, s, c) \
        operator_declarations[operator_declaration_count++] = { \
            sym.f, s, SymbolCategory::c, OperatorInputDomain::None, \
            OperatorOutputRange::None, OperatorRegime::None, \
            ColdEvaluable::No, BareIdentity::Native \
        };
    #include "symbols.def"
    #undef SYM

    #define SYM(f, s, c)
    #define OP_META(f, domain, range, regime_value, cold, identity) \
        do { \
            OperatorDeclaration* declaration = const_cast<OperatorDeclaration*>( \
                find_operator_declaration(sym.f)); \
            if (declaration) { \
                declaration->input_domain = OperatorInputDomain::domain; \
                declaration->output_range = OperatorOutputRange::range; \
                declaration->regime = OperatorRegime::regime_value; \
                declaration->cold_evaluable = ColdEvaluable::cold; \
                declaration->bare_identity = BareIdentity::identity; \
            } \
        } while (false);
    #include "symbols.def"
    #undef OP_META
    #undef SYM

    symbols_initialized = true;
    init_form_table();
}

const OperatorDeclaration* GraphBuilder::find_operator_declaration(SymbolID symbol) {
    for (uint16_t i = 0; i < operator_declaration_count; ++i) {
        if (operator_declarations[i].symbol == symbol) {
            return &operator_declarations[i];
        }
    }
    return nullptr;
}

static OperatorNamespace parse_namespace_name(const char* name, size_t length) {
    if ((length == 1 && name[0] == 'n') ||
        (length == 4 && std::strncmp(name, "norm", 4) == 0)) {
        return OperatorNamespace::Normalized;
    }
    if ((length == 1 && name[0] == 'r') ||
        (length == 3 && std::strncmp(name, "rad", 3) == 0)) {
        return OperatorNamespace::Radians;
    }
    if ((length == 1 && name[0] == 'u') ||
        (length == 3 && std::strncmp(name, "uni", 3) == 0)) {
        return OperatorNamespace::Unipolar;
    }
    if ((length == 1 && name[0] == 'b') ||
        (length == 2 && std::strncmp(name, "bi", 2) == 0)) {
        return OperatorNamespace::Bipolar;
    }
    if (length == 3 && std::strncmp(name, "lfo", 3) == 0) {
        return OperatorNamespace::Lfo;
    }
    if (length == 4 && std::strncmp(name, "blfo", 4) == 0) {
        return OperatorNamespace::BipolarLfo;
    }
    if (length == 3 && std::strncmp(name, "osc", 3) == 0) {
        return OperatorNamespace::Osc;
    }
    if ((length == 1 && name[0] == 'k') ||
        (length == 4 && std::strncmp(name, "once", 4) == 0)) {
        return OperatorNamespace::Cold;
    }
    if (length == 3 && std::strncmp(name, "raw", 3) == 0) {
        return OperatorNamespace::Raw;
    }
    return OperatorNamespace::Unknown;
}

NamespacedOperator GraphBuilder::resolve_namespaced_operator(SymbolID symbol) {
    NamespacedOperator resolved;
    const String& spelling = getSymbolString(symbol);
    if (spelling == "/") return resolved;

    const char* text = spelling.c_str();
    const size_t length = spelling.length();
    const char* slash = std::strchr(text, '/');
    if (!slash) return resolved;
    if (slash == text || slash == text + length - 1 ||
        std::strchr(slash + 1, '/') != nullptr) {
        resolved.name_space = OperatorNamespace::Malformed;
        return resolved;
    }

    resolved.namespace_span_len = static_cast<uint16_t>(slash - text);
    resolved.name_space = parse_namespace_name(text, resolved.namespace_span_len);
    if (resolved.name_space == OperatorNamespace::Unknown) return resolved;

    auto& interner = SymbolIntern::getInstance();
    resolved.base_symbol = interner.getID(String(
        slash + 1, static_cast<unsigned int>(length - resolved.namespace_span_len - 1)));
    if (resolved.base_symbol != SymbolIntern::INVALID_ID) {
        resolved.declaration = find_operator_declaration(resolved.base_symbol);
    }
    return resolved;
}

bool GraphBuilder::namespace_applies(
    OperatorNamespace name_space, const OperatorDeclaration& declaration) {
    switch (name_space) {
        case OperatorNamespace::Normalized:
        case OperatorNamespace::Radians:
            return declaration.input_domain == OperatorInputDomain::Angle ||
                   declaration.input_domain == OperatorInputDomain::Phase;
        case OperatorNamespace::Unipolar:
        case OperatorNamespace::Bipolar:
            return declaration.output_range != OperatorOutputRange::None;
        case OperatorNamespace::Lfo:
        case OperatorNamespace::BipolarLfo:
            return declaration.regime == OperatorRegime::PureShaper;
        case OperatorNamespace::Cold:
            return declaration.cold_evaluable == ColdEvaluable::Yes;
        case OperatorNamespace::Raw:
            return declaration.category != SymbolCategory::none;
        case OperatorNamespace::Osc:
            return false;
        case OperatorNamespace::None:
        case OperatorNamespace::Unknown:
        case OperatorNamespace::Malformed:
            return false;
    }
    return false;
}

void GraphBuilder::init_form_table() {
    if (form_table_sorted) return;
    form_table_count = 0;

    auto add = [](SymbolID s, uint16_t (GraphBuilder::*h)(TokenStream&, Scope&, TimeContext&)) {
        if (form_table_count < FORM_TABLE_CAPACITY) {
            form_table[form_table_count++] = {s, h};
        }
    };

    // Time transforms
    add(sym.time_as,      &GraphBuilder::compile_eval_at_time);
    add(sym.premap,       &GraphBuilder::compile_eval_at_time);
    add(sym.rate_as,      &GraphBuilder::compile_rate_as);
    add(sym.fast,         &GraphBuilder::compile_fast);
    add(sym.slow,         &GraphBuilder::compile_slow);
    add(sym.offset,       &GraphBuilder::compile_offset);
    add(sym.shift,        &GraphBuilder::compile_shift);
    add(sym.loop_at,      &GraphBuilder::compile_loop_at);
    add(sym.eval_at_time, &GraphBuilder::compile_eval_at_time);

    // Control flow
    add(sym.if_,          &GraphBuilder::compile_if);
    add(sym.let_,         &GraphBuilder::compile_let);
    add(sym.do_,          &GraphBuilder::compile_do);
    add(sym.scope,        &GraphBuilder::compile_do);       // alias
    add(sym.for_,         &GraphBuilder::compile_for);
    add(sym.while_,       &GraphBuilder::compile_while_gate);

    // Domain signal functions
    add(sym.step,         &GraphBuilder::compile_step);
    add(sym.seq,          &GraphBuilder::compile_seq);
    add(sym.from_list,    &GraphBuilder::compile_seq);      // alias
    add(sym.euclid,       &GraphBuilder::compile_euclid);
    add(sym.eu,           &GraphBuilder::compile_euclid);   // alias
    add(sym.fm,           &GraphBuilder::compile_fm);
    add(sym.interp,       &GraphBuilder::compile_interp);
    add(sym.flatseq,      &GraphBuilder::compile_interp);   // alias
    add(sym.dm,           &GraphBuilder::compile_dm);
    add(sym.range,        &GraphBuilder::compile_range);
    add(sym.gatesw,       &GraphBuilder::compile_gatesw);
    add(sym.random_,      &GraphBuilder::compile_random);
    add(sym.index_rand,   &GraphBuilder::compile_index_rand);

    // Ratio-rhythm functions
    add(sym.rpulse,       &GraphBuilder::compile_rpulse);
    add(sym.rstep,        &GraphBuilder::compile_rstep);
    add(sym.ridx,         &GraphBuilder::compile_ridx);
    add(sym.rwarp,        &GraphBuilder::compile_rwarp);

    // State
    add(sym.integrate,    &GraphBuilder::compile_integrate);

    // UGens — primary names
    add(sym.phasor_,      &GraphBuilder::compile_phasor);
    add(sym.lfo,          &GraphBuilder::compile_lfo);
    add(sym.blfo,         &GraphBuilder::compile_blfo);
    add(sym.slew,         &GraphBuilder::compile_slew);
    add(sym.one_pole,     &GraphBuilder::compile_one_pole);
    add(sym.env_follow,   &GraphBuilder::compile_env_follow);
    add(sym.sah,          &GraphBuilder::compile_sah);
    add(sym.noise,        &GraphBuilder::compile_noise);
    add(sym.toggle,       &GraphBuilder::compile_toggle);
    add(sym.count,        &GraphBuilder::compile_count);

    // Compatibility aliases unrelated to the namespace cut.
    add(sym.envelope_follower, &GraphBuilder::compile_env_follow);
    add(sym.latch,        &GraphBuilder::compile_sah);

    // Live-edit
    add(sym.live_edit,    &GraphBuilder::compile_live_edit);

    // Output feedback
    add(sym.prev,         &GraphBuilder::compile_prev);

    // Sort by SymbolID for binary search
    std::sort(form_table, form_table + form_table_count,
              [](const FormEntry& a, const FormEntry& b) { return a.sym < b.sym; });
    form_table_sorted = true;
}

// ── Scope ───────────────────────────────────────────────────────────────────

bool Scope::bind(SymbolID name, uint16_t node_index) {
    if (local_count < MAX_LOCAL_BINDINGS) {
        locals[local_count++] = { name, node_index };
        return true;
    }
    return false;
}

const Scope::Binding* Scope::find(SymbolID name) const {
    // Search local scope first, then parent
    for (int i = (int)local_count - 1; i >= 0; i--) {
        if (locals[i].name == name) return &locals[i];
    }
    if (parent) return parent->find(name);
    return nullptr;
}

// ── GraphBuilder Construction ───────────────────────────────────────────────

GraphBuilder::GraphBuilder(NodePool& p, CellStore& c, const SourceArena& s)
    : pool(p), cells(c), source(s)
{
    init_symbols();
    live_slot_count_at_start = pool.live_slot_count;
}

void GraphBuilder::remember_live_slot(uint16_t slot_index) {
    if (slot_index >= live_slot_count_at_start) return;
    for (uint16_t i = 0; i < live_slot_undo_count; i++) {
        if (live_slot_undo[i].slot_index == slot_index) return;
    }
    if (live_slot_undo_count >= MAX_LIVE_SLOT_UNDO) return;
    const NodePool::LiveSlot& slot = pool.live_slots[slot_index];
    LiveSlotUndo& undo = live_slot_undo[live_slot_undo_count++];
    undo.slot_index = slot_index;
    undo.value = slot.value;
    undo.min_val = slot.min_val;
    undo.max_val = slot.max_val;
    undo.seed = slot.seed;
}

void GraphBuilder::rollback_live_slots() {
    for (uint16_t i = 0; i < live_slot_undo_count; i++) {
        const LiveSlotUndo& undo = live_slot_undo[i];
        NodePool::LiveSlot& slot = pool.live_slots[undo.slot_index];
        slot.value = undo.value;
        slot.min_val = undo.min_val;
        slot.max_val = undo.max_val;
        slot.seed = undo.seed;
    }
    for (uint16_t i = live_slot_count_at_start; i < pool.live_slot_count; i++)
        pool.live_slots[i] = NodePool::LiveSlot{};
    pool.live_slot_count = live_slot_count_at_start;
}

// ── Helpers ─────────────────────────────────────────────────────────────────

bool GraphBuilder::is_const(uint16_t node_idx) const {
    return node_idx != NODE_NONE && pool.nodes[node_idx].op == NodeOp::Const;
}

Sample GraphBuilder::const_value(uint16_t node_idx) const {
    return pool.nodes[node_idx].imm;
}

void GraphBuilder::add_dependency(SymbolID s) {
    if (s >= MAX_CELLS) {
        report_error_at_cat(
            DiagnosticCategory::Overflow, 0, 0,
            "Cell dependency exceeds the retained definition range",
            "Remove unused definitions or reuse an existing name");
        return;
    }
    const CellIndex cell_index = static_cast<CellIndex>(s);
    for (uint8_t i = 0; i < dep_count; i++) {
        if (dep_cells[i] == cell_index) return;
    }
    if (dep_count < MAX_OUTPUT_DEPS) {
        dep_cells[dep_count++] = cell_index;
        return;
    }
    report_error_at_cat(
        DiagnosticCategory::Overflow, 0, 0,
        "Too many distinct cell dependencies in one program",
        "Split the program into smaller outputs or reduce referenced definitions");
}

bool GraphBuilder::is_in_inline_stack(SymbolID s) const {
    for (uint8_t i = 0; i < inline_depth; i++) {
        if (inline_stack[i] == s) return true;
    }
    return false;
}

void GraphBuilder::push_inline_stack(SymbolID s) {
    if (inline_depth < MAX_INLINE_DEPTH) {
        inline_stack[inline_depth++] = s;
    }
}

void GraphBuilder::pop_inline_stack() {
    if (inline_depth > 0) inline_depth--;
}

// ── Error reporting ─────────────────────────────────────────────────────────

uint16_t GraphBuilder::report_error(const Token& tok, const char* message,
                                     const char* suggestion) {
    return report_error_at(tok.span_start, tok.span_len, message, suggestion);
}

uint16_t GraphBuilder::report_error_at(uint16_t span_start, uint16_t span_len,
                                        const char* message, const char* suggestion) {
    return report_error_at_cat(DiagnosticCategory::Runtime,
                               span_start, span_len, message, suggestion);
}

uint16_t GraphBuilder::report_error_cat(DiagnosticCategory cat, const Token& tok,
                                         const char* message, const char* suggestion) {
    return report_error_at_cat(cat, tok.span_start, tok.span_len, message, suggestion);
}

uint16_t GraphBuilder::report_error_at_cat(DiagnosticCategory cat,
                                            uint16_t span_start, uint16_t span_len,
                                            const char* message, const char* suggestion) {
    if (diagnostic_count < MAX_DIAGNOSTICS) {
        diagnostics[diagnostic_count++] = {
            DiagnosticSeverity::Error, cat,
            span_start, span_len, message, suggestion
        };
    }
    has_error = true;
    return NODE_NONE;
}

// Static buffers for fuzzy match error messages (avoids heap allocation).
// These persist for the lifetime of the diagnostic, which is fine since
// graph building is single-threaded and diagnostics are copied out.
static char fuzzy_msg_buf[128];
static char fuzzy_sug_buf[128];

uint16_t GraphBuilder::report_error_with_fuzzy_match(SymbolID sym_id,
                                                      uint16_t span_start,
                                                      uint16_t span_len) {
    auto& si = SymbolIntern::getInstance();
    const String& unknown_str = si.getString(sym_id);

    struct RemovedName {
        const char* name;
        const char* replacement;
        const char* suggestion;
    };
    static constexpr RemovedName removed_names[] = {
        {"usin", "sin", "Try: (sin phasor)"},
        {"ucos", "cos", "Try: (cos phasor)"},
        {"osc", "lfo/sin", "Try: (lfo/sin 2)"},
        {"tri-osc", "lfo/tri", "Try: (lfo/tri 2)"},
        {"sqr-osc", "lfo/sqr", "Try: (lfo/sqr 2)"},
    };
    for (const RemovedName& removed : removed_names) {
        if (unknown_str == removed.name) {
            snprintf(fuzzy_msg_buf, sizeof(fuzzy_msg_buf),
                     "'%s' was removed in v1.2.0; use '%s'",
                     removed.name, removed.replacement);
            return report_error_at_cat(DiagnosticCategory::UndefinedName,
                                       span_start, span_len,
                                       fuzzy_msg_buf, removed.suggestion);
        }
    }

    SymbolID match = find_fuzzy_match(sym_id, cells);

    if (match != SymbolIntern::INVALID_ID) {
        const String& match_str = si.getString(match);
        snprintf(fuzzy_msg_buf, sizeof(fuzzy_msg_buf),
                 "Unknown '%s'. Did you mean '%s'?",
                 unknown_str.c_str(), match_str.c_str());
        snprintf(fuzzy_sug_buf, sizeof(fuzzy_sug_buf),
                 "Try: %s", match_str.c_str());
        return report_error_at_cat(DiagnosticCategory::UndefinedName,
                                   span_start, span_len,
                                   fuzzy_msg_buf, fuzzy_sug_buf);
    }

    return report_error_at_cat(DiagnosticCategory::UndefinedName,
                               span_start, span_len,
                               "Unknown name",
                               "Check your spelling");
}

uint16_t GraphBuilder::report_warning(uint16_t span_start, uint16_t span_len,
                                       const char* message, const char* suggestion) {
    if (diagnostic_count < MAX_DIAGNOSTICS) {
        diagnostics[diagnostic_count++] = {
            DiagnosticSeverity::Warning, DiagnosticCategory::Runtime,
            span_start, span_len, message, suggestion
        };
    }
    return NODE_NONE; // warnings don't abort compilation
}

// ── Side-effect detection ───────────────────────────────────────────────────
// All symbols tagged "side_effect" in symbols.def.

bool GraphBuilder::is_side_effect_form(SymbolID op) const {
    return op == sym.define || op == sym.def || op == sym.defn ||
           op == sym.defun || op == sym.defs || op == sym.set ||
           op == sym.defstate ||
           op == sym.zeros_ || op == sym.get_expr ||
           op == sym.set_bpm || op == sym.set_time_sig ||
           op == sym.useq_clear || op == sym.set_time_offset ||
           op == sym.nudge_time || op == sym.useq_play ||
           op == sym.useq_pause || op == sym.useq_stop ||
           op == sym.useq_rewind || op == sym.q_zeros ||
           op == sym.q_crossings || op == sym.q_range ||
           op == sym.q_explain
#if USEQ_HAS_SYNTH_ENGINE
           || op == sym.synth
#endif
           ;
}

// ── Operator classification ─────────────────────────────────────────────────
// Uses cached symbol IDs from init_symbols() — no intern() calls at runtime.

bool GraphBuilder::is_arithmetic_op(SymbolID op) const {
    return op == sym.plus || op == sym.minus || op == sym.star ||
           op == sym.slash || op == sym.mod_pct ||
           op == sym.min_ || op == sym.max_;
}

bool GraphBuilder::is_comparison_op(SymbolID op) const {
    return op == sym.gt || op == sym.lt || op == sym.ge ||
           op == sym.le || op == sym.eq;
}

bool GraphBuilder::is_logic_op(SymbolID op) const {
    return op == sym.not_ || op == sym.and_ || op == sym.or_;
}

bool GraphBuilder::is_unary_math(SymbolID op) const {
    return op == sym.sin_ || op == sym.cos_ || op == sym.tan_ ||
           op == sym.abs_ || op == sym.floor_ || op == sym.ceil_ ||
           op == sym.sqrt_ || op == sym.neg || op == sym.frac_ ||
           op == sym.bsin || op == sym.bcos ||
           op == sym.bi_to_uni || op == sym.b_to_u ||
           op == sym.uni_to_bi || op == sym.u_to_b;
}

bool GraphBuilder::is_binary_math(SymbolID op) const {
    return op == sym.pow_ || op == sym.expt || op == sym.mod_ || op == sym.pulse;
}

bool GraphBuilder::is_ternary_math(SymbolID op) const {
    return op == sym.clamp || op == sym.lerp || op == sym.scale;
}

NodeOp GraphBuilder::arithmetic_sym_to_op(SymbolID op) const {
    if (op == sym.plus)    return NodeOp::Add;
    if (op == sym.minus)   return NodeOp::Sub;
    if (op == sym.star)    return NodeOp::Mul;
    if (op == sym.slash)   return NodeOp::Div;
    if (op == sym.mod_pct) return NodeOp::Mod;
    if (op == sym.min_)    return NodeOp::Min;
    if (op == sym.max_)    return NodeOp::Max;
    return NodeOp::Add;
}

NodeOp GraphBuilder::comparison_sym_to_op(SymbolID op) const {
    if (op == sym.gt) return NodeOp::CmpGt;
    if (op == sym.lt) return NodeOp::CmpLt;
    if (op == sym.ge) return NodeOp::CmpGe;
    if (op == sym.le) return NodeOp::CmpLe;
    if (op == sym.eq) return NodeOp::CmpEq;
    return NodeOp::CmpEq;
}

NodeOp GraphBuilder::unary_sym_to_op(SymbolID op) const {
    if (op == sym.sin_)     return NodeOp::Sin;
    if (op == sym.cos_)     return NodeOp::Cos;
    if (op == sym.tan_)     return NodeOp::Tan;
    if (op == sym.abs_)     return NodeOp::Abs;
    if (op == sym.floor_)   return NodeOp::Floor;
    if (op == sym.ceil_)    return NodeOp::Ceil;
    if (op == sym.sqrt_)    return NodeOp::Sqrt;
    if (op == sym.neg)      return NodeOp::Neg;
    if (op == sym.frac_)    return NodeOp::Frac;
    if (op == sym.bsin)     return NodeOp::Sin;
    if (op == sym.bcos)     return NodeOp::Cos;
    if (op == sym.bi_to_uni || op == sym.b_to_u) return NodeOp::BiToUni;
    if (op == sym.uni_to_bi || op == sym.u_to_b) return NodeOp::UniToBi;
    return NodeOp::Abs;
}

bool GraphBuilder::is_output_symbol(SymbolID op) {
    // Check if symbol matches a1-a8, d1-d8, s1-s8
    const String& name = getSymbolString(op);
    if (name.length() < 2 || name.length() > 2) return false;
    char prefix = name[0];
    char digit = name[1];
    if (digit < '1' || digit > '8') return false;
    return prefix == 'a' || prefix == 'd' || prefix == 's';
}

uint16_t GraphBuilder::resolve_output_index(SymbolID op) {
    const String& name = getSymbolString(op);
    return output_name_to_index(name.c_str());
}

uint16_t GraphBuilder::resolve_hardware_input(SymbolID sym_id) {
    const String& name = getSymbolString(sym_id);
    if (name == "in1")  return 0;   // INP_I1
    if (name == "in2")  return 1;   // INP_I2
    if (name == "ain1") return 8;   // INP_AI1 (was incorrectly 2, which is INP_M1)
    if (name == "ain2") return 9;   // INP_AI2 (was incorrectly 3, which is INP_M2)
#ifdef USEQ_EXTENDED_INPUTS
    // Hosts with more jacks than the hardware (the VCV Rack module) expose
    // in3-in8 at slots 16-21 and ain3-ain8 at slots 22-27, past the
    // INP_* hardware layout. Hardware builds keep rejecting these names.
    const char* s = name.c_str();
    if (s[0] == 'i' && s[1] == 'n' && s[2] >= '3' && s[2] <= '8' && s[3] == '\0')
        return static_cast<uint16_t>(16 + (s[2] - '3'));
    if (s[0] == 'a' && s[1] == 'i' && s[2] == 'n' && s[3] >= '3' && s[3] <= '8' &&
        s[4] == '\0')
        return static_cast<uint16_t>(22 + (s[3] - '3'));
#endif
    // knobs, etc. can be added later
    return NODE_NONE;
}

void GraphBuilder::skip_form(TokenStream& ts) {
    int depth = 0;
    while (!ts.at_end()) {
        Token tok = ts.consume();
        if (tok.kind == TokenKind::LParen || tok.kind == TokenKind::LBracket) depth++;
        if (tok.kind == TokenKind::RParen || tok.kind == TokenKind::RBracket) {
            if (depth <= 0) return;
            depth--;
        }
        if (depth == 0 && tok.kind != TokenKind::LParen && tok.kind != TokenKind::LBracket) return;
    }
}

void GraphBuilder::report_oversized_vector(TokenStream& ts,
                                           const Token& excess) {
    while (ts.peek().kind != TokenKind::RBracket && !ts.at_end())
        skip_form(ts);
    ts.expect(TokenKind::RBracket);
    report_error_at_cat(
        DiagnosticCategory::Overflow,
        excess.span_start, excess.span_len,
        "A vector can contain at most 64 elements",
        "Remove elements until the vector has 64 or fewer");
}

// ── Temporal Templates ──────────────────────────────────────────────────────

uint16_t GraphBuilder::expand_beat(TimeContext& ctx) {
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t rate = pool.make_binop(NodeOp::Div, bpm, pool.make_const(60.0));
    uint16_t phase = pool.make_binop(NodeOp::Mul, ctx.t_node, rate);
    return pool.make_binop(NodeOp::Mod, phase, pool.make_const(1.0));
}

uint16_t GraphBuilder::expand_bar(TimeContext& ctx) {
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t bpb = pool.make_cell_load(sym.beats_per_bar);
    uint16_t rate = pool.make_binop(NodeOp::Div,
                        pool.make_binop(NodeOp::Div, bpm, pool.make_const(60.0)), bpb);
    uint16_t phase = pool.make_binop(NodeOp::Mul, ctx.t_node, rate);
    return pool.make_binop(NodeOp::Mod, phase, pool.make_const(1.0));
}

uint16_t GraphBuilder::expand_phrase(TimeContext& ctx) {
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t bpb = pool.make_cell_load(sym.beats_per_bar);
    uint16_t bpp = pool.make_cell_load(sym.bars_per_phrase);
    uint16_t rate = pool.make_binop(NodeOp::Div,
                        pool.make_binop(NodeOp::Div,
                            pool.make_binop(NodeOp::Div, bpm, pool.make_const(60.0)), bpb), bpp);
    uint16_t phase = pool.make_binop(NodeOp::Mul, ctx.t_node, rate);
    return pool.make_binop(NodeOp::Mod, phase, pool.make_const(1.0));
}

uint16_t GraphBuilder::expand_section(TimeContext& ctx) {
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t bpb = pool.make_cell_load(sym.beats_per_bar);
    uint16_t bpp = pool.make_cell_load(sym.bars_per_phrase);
    uint16_t pps = pool.make_cell_load(sym.phrases_per_section);
    uint16_t rate = pool.make_binop(NodeOp::Div,
                        pool.make_binop(NodeOp::Div,
                            pool.make_binop(NodeOp::Div,
                                pool.make_binop(NodeOp::Div, bpm, pool.make_const(60.0)), bpb), bpp), pps);
    uint16_t phase = pool.make_binop(NodeOp::Mul, ctx.t_node, rate);
    return pool.make_binop(NodeOp::Mod, phase, pool.make_const(1.0));
}

uint16_t GraphBuilder::expand_beat_num(TimeContext& ctx) {
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t rate = pool.make_binop(NodeOp::Div, bpm, pool.make_const(60.0));
    uint16_t count = pool.make_binop(NodeOp::Mul, ctx.t_node, rate);
    return pool.make_unary(NodeOp::Floor, count);
}

uint16_t GraphBuilder::expand_bar_num(TimeContext& ctx) {
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t bpb = pool.make_cell_load(sym.beats_per_bar);
    uint16_t rate = pool.make_binop(NodeOp::Div,
                        pool.make_binop(NodeOp::Div, bpm, pool.make_const(60.0)), bpb);
    uint16_t count = pool.make_binop(NodeOp::Mul, ctx.t_node, rate);
    return pool.make_unary(NodeOp::Floor, count);
}

// ── Expression Compilation ──────────────────────────────────────────────────

uint16_t GraphBuilder::compile_expr(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // Nesting-depth guard: compile_expr recurses on nested forms on the small
    // RP2040 stack (this runs inside tick() for live edits). Abort with a clear
    // diagnostic before a deeply-nested program can overflow the hardware stack.
    // RAII guard decrements on every return path.
    struct DepthGuard {
        uint16_t& d;
        DepthGuard(uint16_t& d_) : d(d_) { ++d; }
        ~DepthGuard() { --d; }
    } depth_guard(compile_depth);
    if (compile_depth > MAX_COMPILE_DEPTH) {
        Token tok = ts.peek();
        // Consume one token so error-recovery callers keep making progress.
        if (tok.kind == TokenKind::LParen) {
            skip_form(ts);
        } else if (tok.kind != TokenKind::RParen && tok.kind != TokenKind::Eof) {
            ts.consume();
        }
        return report_error_cat(DiagnosticCategory::Syntax, tok,
                                "Expression nested too deeply",
                                "Simplify or split this deeply-nested form");
    }

    // If already in error state, still consume one expression to keep the
    // token stream advancing (prevents infinite loops in variadic callers).
    if (has_error) {
        Token tok = ts.peek();
        if (tok.kind == TokenKind::LParen) {
            skip_form(ts);
        } else if (tok.kind != TokenKind::RParen && tok.kind != TokenKind::Eof) {
            ts.consume();
        }
        return NODE_NONE;
    }

    Token tok = ts.peek();

    // Number literal
    if (tok.kind == TokenKind::Number) {
        ts.consume();
        return pool.make_const(tok.number);
    }

    // Symbol
    if (tok.kind == TokenKind::Symbol) {
        ts.consume();
        return compile_symbol(tok.symbol, scope, ctx, tok.span_start, tok.span_len);
    }

    // Vector literal [1 2 3]
    if (tok.kind == TokenKind::LBracket) {
        return compile_vector_literal(ts, scope, ctx);
    }

    // List form (op args...)
    if (tok.kind == TokenKind::LParen) {
        ts.consume(); // eat '('
        Token op_tok = ts.peek();
        if (op_tok.kind == TokenKind::RParen) {
            ts.consume();
            return pool.make_const(0.0); // empty list
        }

        // A nested lambda is a valid callable head:
        // ((fn [x y] (+ x y)) 2 3)
        // It must be handled before consuming the head as a normal symbol.
        // Other non-symbol heads retain the ordinary syntax diagnostic.
        bool nested_lambda = op_tok.kind == TokenKind::LParen &&
            ts.pos + 1 < ts.count &&
            ts.tokens[ts.pos + 1].kind == TokenKind::Symbol &&
            (ts.tokens[ts.pos + 1].symbol == sym.fn ||
             ts.tokens[ts.pos + 1].symbol == sym.lambda);

        uint16_t result = NODE_NONE;
        if (nested_lambda) {
            result = compile_inline_lambda_call(ts, scope, ctx);
        } else {
            // Leave a non-lambda list head intact so error recovery can skip
            // the complete nested form instead of stopping at its close.
            if (op_tok.kind != TokenKind::LParen) ts.consume();
            if (op_tok.kind != TokenKind::Symbol) {
                result = report_error_cat(DiagnosticCategory::Syntax, op_tok,
                                          "Expected a function name after '('",
                                          "Try: (sin (* t 440))");
            } else {
                result = compile_form(op_tok.symbol, ts, scope, ctx, op_tok);
            }
        }

        // If compile_form errored, skip any unconsumed args to avoid hangs
        if (has_error) {
            while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
                if (ts.peek().kind == TokenKind::LParen) {
                    skip_form(ts);
                } else {
                    ts.consume();
                }
            }
        }
        // Catch unconsumed arguments: if the form compiled without error but
        // left extra tokens before the closing paren, report a clear arity
        // error naming the function.  Previously these extras silently
        // desynchronised the token stream, producing confusing errors later.
        if (!has_error && !nested_lambda &&
            ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
            result = report_error_at_cat(DiagnosticCategory::Arity,
                op_tok.span_start, op_tok.span_len,
                "This function got more arguments than expected",
                "Remove the extra arguments");
            while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
                if (ts.peek().kind == TokenKind::LParen) {
                    skip_form(ts);
                } else {
                    ts.consume();
                }
            }
        }
        ts.expect(TokenKind::RParen);
        return result;
    }

    if (tok.kind == TokenKind::Eof) {
        return report_error_cat(DiagnosticCategory::Syntax, tok,
                                "Unexpected end of expression",
                                "Expression seems incomplete");
    }

    return report_error_cat(DiagnosticCategory::Syntax, tok,
                            "Unexpected token",
                            "Expected a number, name, or '('");
}

uint16_t GraphBuilder::compile_inline_lambda_call(TokenStream& ts,
                                                   Scope& scope,
                                                   TimeContext& ctx) {
    // The caller has identified the next form as a lambda head. Capture its
    // body before compiling the call arguments, since the arguments live
    // after the lambda's closing parenthesis in the outer token stream.
    Token lambda_open = ts.consume(); // '('
    Token lambda_tok = ts.consume();  // fn or lambda
    if (lambda_open.kind != TokenKind::LParen ||
        lambda_tok.kind != TokenKind::Symbol ||
        (lambda_tok.symbol != sym.fn && lambda_tok.symbol != sym.lambda)) {
        return report_error_cat(DiagnosticCategory::Syntax, lambda_tok,
                                "Expected a lambda form",
                                "Try: ((fn [x] x) 1)");
    }

    Token params_open = ts.consume();
    if (params_open.kind != TokenKind::LBracket) {
        return report_error_cat(DiagnosticCategory::Syntax, params_open,
                                "Lambda parameters must be in a vector",
                                "Try: ((fn [x] x) 1)");
    }

    SymbolID params[MAX_CALLABLE_PARAMS] = {};
    uint8_t param_count = 0;
    while (ts.peek().kind != TokenKind::RBracket && !ts.at_end()) {
        Token param = ts.consume();
        if (param.kind != TokenKind::Symbol) {
            return report_error_cat(DiagnosticCategory::Syntax, param,
                                    "Lambda parameters must be names",
                                    "Try: ((fn [x] x) 1)");
        }
        if (param_count >= MAX_CALLABLE_PARAMS) {
            return report_error_cat(DiagnosticCategory::Overflow, param,
                                    "Too many lambda parameters",
                                    "Use at most 8 parameters");
        }
        params[param_count++] = param.symbol;
    }
    if (!ts.expect(TokenKind::RBracket)) {
        return report_error_cat(DiagnosticCategory::Syntax, ts.peek(),
                                "Lambda parameter vector is not closed",
                                "Close the parameter vector with ']'");
    }

    if (ts.peek().kind == TokenKind::RParen || ts.at_end()) {
        return report_error_cat(DiagnosticCategory::Syntax, ts.peek(),
                                "Lambda needs a body expression",
                                "Try: ((fn [x] x) 1)");
    }

    uint16_t body_start = ts.pos;
    skip_form(ts);
    uint16_t body_end = ts.pos;
    if (ts.peek().kind != TokenKind::RParen) {
        return report_error_cat(DiagnosticCategory::Arity, ts.peek(),
                                "Lambda needs exactly one body expression",
                                "Wrap multiple expressions in (do ...)");
    }
    ts.consume(); // close the lambda head

    uint16_t arg_nodes[MAX_CALLABLE_PARAMS] = {};
    uint8_t arg_count = 0;
    while (ts.peek().kind != TokenKind::RParen && arg_count < param_count &&
           !ts.at_end()) {
        uint16_t arg = compile_expr(ts, scope, ctx);
        if (arg == NODE_NONE) return NODE_NONE;
        arg_nodes[arg_count++] = arg;
    }

    if (arg_count != param_count) {
        return report_error_cat(DiagnosticCategory::Arity, lambda_tok,
                                "Wrong number of arguments",
                                "Check the lambda parameters");
    }
    if (ts.peek().kind != TokenKind::RParen) {
        return report_error_cat(DiagnosticCategory::Arity, lambda_tok,
                                "Too many arguments",
                                "Check the lambda parameters");
    }

    Scope inner_scope = {};
    inner_scope.parent = &scope;
    for (uint8_t i = 0; i < arg_count; i++) {
        if (!inner_scope.bind(params[i], arg_nodes[i])) {
            return report_error_cat(DiagnosticCategory::Overflow, lambda_tok,
                                    "Too many lambda bindings",
                                    "Use fewer parameters in the lambda");
        }
    }

    uint16_t body_count = body_end - body_start;
    TokenStream body_ts;
    memcpy(body_ts.tokens, ts.tokens + body_start,
           body_count * sizeof(Token));
    body_ts.count = body_count;
    body_ts.pos = 0;
    return compile_expr(body_ts, inner_scope, ctx);
}

// ── Symbol Resolution ───────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_symbol(SymbolID sym_id, Scope& scope,
                                       TimeContext& ctx,
                                       uint16_t span_start, uint16_t span_len) {
    // 1. Local scope
    if (auto local = scope.find(sym_id)) {
        return local->node_index;
    }

    // 2. Raw time input
    if (sym_id == sym.t) return ctx.t_node;
    if (sym_id == sym.t0) return ctx.base_t_node;
    if (sym_id == sym.ground_time) return ctx.ground_t_node;

    // 2b. dt (time delta)
    if (sym_id == sym.dt) return ctx.dt_node;
    if (sym_id == sym.dt_wall) return ctx.wall_dt_node;

    // 3. Well-known temporal templates
    if (sym_id == sym.beat)     return expand_beat(ctx);
    if (sym_id == sym.bar)      return expand_bar(ctx);
    if (sym_id == sym.phrase)   return expand_phrase(ctx);
    if (sym_id == sym.section)  return expand_section(ctx);
    if (sym_id == sym.beat_num) return expand_beat_num(ctx);
    if (sym_id == sym.bar_num)  return expand_bar_num(ctx);

    // 4. Derived timing
    if (sym_id == sym.beat_dur) {
        uint16_t bpm_load = pool.make_cell_load(sym.bpm);
        uint16_t sixty = pool.make_const(60.0);
        return pool.make_binop(NodeOp::Div, sixty, bpm_load);
    }
    if (sym_id == sym.bar_dur) {
        uint16_t bpm_load = pool.make_cell_load(sym.bpm);
        uint16_t sixty = pool.make_const(60.0);
        uint16_t beat_dur = pool.make_binop(NodeOp::Div, sixty, bpm_load);
        uint16_t bpb_load = pool.make_cell_load(sym.beats_per_bar);
        return pool.make_binop(NodeOp::Mul, beat_dur, bpb_load);
    }

    // 5. Hardware inputs
    uint16_t input_idx = resolve_hardware_input(sym_id);
    if (input_idx != NODE_NONE) {
        return pool.make_input_load(input_idx);
    }

    // 6. Output references — previous tick's value
    if (is_output_symbol(sym_id)) {
        uint16_t idx = resolve_output_index(sym_id);
        return pool.make_prev_output_load(idx);
    }

    // 7. Cell table
    if (sym_id < MAX_CELLS) {
        const Cell& cell = cells.cells[sym_id];
        switch (cell.kind) {
            case CellKind::Number:
                add_dependency(sym_id);
                // State cells (flags 0x02) load from state slot, not const
                if (cell.flags == 0x02) {
                    return pool.make_state_load(cell.data_table_id);
                }
                return pool.make_const(cell.value);

            case CellKind::Data:
                add_dependency(sym_id);
                if (cell.data_table_id >= cells.data_table_count) {
                    return report_error_at_cat(
                        DiagnosticCategory::Overflow,
                        span_start, span_len,
                        "This vector binding has no valid data table",
                        "Redefine the vector or clear exhausted data storage");
                }
                return pool.make_const(cell.value); // length

            case CellKind::Callable: {
                const CallableInfo& info = cells.callables[sym_id];
                if (info.param_count == 0) {
                    // Expression cell — inline the body
                    add_dependency(sym_id);
                    return inline_expression_cell(sym_id, info, scope, ctx);
                }
                // Function with params — not valid as bare symbol
                return report_error_at_cat(DiagnosticCategory::Arity,
                    span_start, span_len,
                    "This is a function — it needs arguments",
                    "Try calling it: (name arg1 arg2)");
            }

            case CellKind::Empty:
                return report_error_with_fuzzy_match(sym_id, span_start, span_len);

            default:
                return pool.make_const(0.0); // nil
        }
    }

    return report_error_with_fuzzy_match(sym_id, span_start, span_len);
}

// ── Inline Expression Cell ──────────────────────────────────────────────────

uint16_t GraphBuilder::inline_expression_cell(SymbolID sym_id, const CallableInfo& info,
                                               Scope& scope, TimeContext& ctx) {
    if (is_in_inline_stack(sym_id)) {
        return report_error_at(0, 0,
            "This definition references itself — recursive definitions can't be used in outputs",
            "Try using 'for' over a fixed collection instead");
    }
    push_inline_stack(sym_id);

    const char* body_src = source.read(info.source_offset);
    if (!body_src) {
        pop_inline_stack();
        return pool.make_const(0.0);
    }

    ParsedProgram body_program;
    body_program.parse(body_src, info.source_length);
    if (!body_program.ok()) {
        pop_inline_stack();
        return report_error_at_cat(
            DiagnosticCategory::Syntax, 0, 0,
            "Stored definition body could not be parsed",
            "Redefine this name with valid source");
    }

    const char* saved_base = source_base;
    source_base = body_src;
    uint16_t result = compile_expr(body_program.stream, scope, ctx);
    source_base = saved_base;
    pop_inline_stack();
    return result;
}

// ── Form Compilation ────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_waveform(
    SymbolID waveform, OperatorNamespace name_space, TokenStream& ts,
    Scope& scope, TimeContext& ctx, Token op_tok) {
    const bool is_pulse = waveform == sym.pulse;
    uint16_t width = pool.make_const(0.5);
    uint16_t input = NODE_NONE;

    if (is_pulse) {
        if (ts.peek().kind == TokenKind::RParen) {
            return report_error_at_cat(
                DiagnosticCategory::Arity, op_tok.span_start, op_tok.span_len,
                "pulse needs a width followed by a phasor",
                "Try: (pulse 0.5 beat)");
        }
        width = compile_expr(ts, scope, ctx);
        if (width == NODE_NONE) return NODE_NONE;
        if (ts.peek().kind == TokenKind::RParen) {
            return report_error_at_cat(
                DiagnosticCategory::Arity, op_tok.span_start, op_tok.span_len,
                "pulse needs a final phasor argument",
                "Try: (pulse 0.5 beat)");
        }
        input = compile_expr(ts, scope, ctx);
    } else {
        if (ts.peek().kind == TokenKind::RParen) {
            return report_error_at_cat(
                DiagnosticCategory::Arity, op_tok.span_start, op_tok.span_len,
                "This waveform needs exactly one input value",
                "Put the driving phasor last");
        }
        input = compile_expr(ts, scope, ctx);
    }
    if (input == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind != TokenKind::RParen) {
        return report_error_at_cat(
            DiagnosticCategory::Arity, op_tok.span_start, op_tok.span_len,
            "This waveform got more arguments than expected",
            "Remove the extra arguments");
    }

    constexpr Sample FULL_TURN_RADIANS = 6.28318530717958647692;
    const bool is_trig = waveform == sym.sin_ || waveform == sym.cos_ ||
                         waveform == sym.bsin || waveform == sym.bcos ||
                         waveform == sym.tan_;
    const bool cosine = waveform == sym.cos_ || waveform == sym.bcos;
    const bool bipolar_bare = waveform == sym.bsin || waveform == sym.bcos;

    uint16_t phase_or_angle = input;
    if (is_trig) {
        if (name_space != OperatorNamespace::Radians &&
            name_space != OperatorNamespace::Raw) {
            phase_or_angle = pool.make_binop(
                NodeOp::Mul, input, pool.make_const(FULL_TURN_RADIANS));
        }
    } else if (name_space == OperatorNamespace::Radians) {
        phase_or_angle = pool.make_binop(
            NodeOp::Div, input, pool.make_const(FULL_TURN_RADIANS));
    }

    uint16_t result = NODE_NONE;
    if (is_trig) {
        result = pool.make_unary(
            waveform == sym.tan_ ? NodeOp::Tan
                                 : (cosine ? NodeOp::Cos : NodeOp::Sin),
            phase_or_angle);
    } else if (waveform == sym.tri) {
        result = pool.make_unary(NodeOp::Tri, phase_or_angle);
    } else if (waveform == sym.sqr) {
        result = pool.make_unary(NodeOp::Sqr, phase_or_angle);
    } else if (waveform == sym.saw) {
        result = pool.make_unary(NodeOp::Frac, phase_or_angle);
    } else if (waveform == sym.pulse) {
        result = pool.make_binop(NodeOp::Pulse, phase_or_angle, width);
    }

    if (result == NODE_NONE) {
        return report_error_cat(
            DiagnosticCategory::UndefinedName, op_tok,
            "This operator has no waveform adapter",
            "Use one of sin, cos, saw, tri, sqr, or pulse");
    }

    const OperatorDeclaration* declaration =
        find_operator_declaration(waveform);
    const OperatorOutputRange natural_range = declaration
        ? declaration->output_range
        : OperatorOutputRange::None;

    bool want_unipolar = false;
    bool want_bipolar = false;
    switch (name_space) {
        case OperatorNamespace::Unipolar:
            want_unipolar = true;
            break;
        case OperatorNamespace::Bipolar:
            want_bipolar = true;
            break;
        case OperatorNamespace::Normalized:
            want_unipolar = !bipolar_bare;
            want_bipolar = bipolar_bare;
            break;
        case OperatorNamespace::None:
            want_unipolar = waveform == sym.sin_ || waveform == sym.cos_ ||
                            natural_range == OperatorOutputRange::Unipolar;
            want_bipolar = bipolar_bare;
            break;
        case OperatorNamespace::Radians:
        case OperatorNamespace::Raw:
            want_bipolar = natural_range == OperatorOutputRange::Bipolar;
            want_unipolar = natural_range == OperatorOutputRange::Unipolar;
            break;
        default:
            break;
    }

    if (want_unipolar && natural_range == OperatorOutputRange::Bipolar) {
        result = pool.make_unary(NodeOp::BiToUni, result);
    } else if (want_bipolar && natural_range == OperatorOutputRange::Unipolar) {
        result = pool.make_unary(NodeOp::UniToBi, result);
    }
    return result;
}

uint16_t GraphBuilder::compile_lfo_namespace(
    SymbolID waveform, bool bipolar, TokenStream& ts, Scope& scope,
    TimeContext& ctx, Token op_tok) {
    uint16_t wave_type = 0;
    if (waveform == sym.sin_ || waveform == sym.bsin) wave_type = 0;
    else if (waveform == sym.tri) wave_type = 1;
    else if (waveform == sym.saw) wave_type = 2;
    else if (waveform == sym.sqr || waveform == sym.pulse) wave_type = 3;
    else if (waveform == sym.cos_ || waveform == sym.bcos) wave_type = 4;
    else {
        return report_error_cat(
            DiagnosticCategory::UndefinedName, op_tok,
            "This operator has no free-running form",
            "Use lfo/sin, lfo/cos, lfo/saw, lfo/tri, or lfo/sqr");
    }

    uint16_t result = build_lfo(ts, scope, ctx, wave_type);
    if (result == NODE_NONE) return NODE_NONE;
    const bool base_is_bipolar = waveform == sym.bsin || waveform == sym.bcos;
    if (bipolar || base_is_bipolar) {
        result = pool.make_unary(NodeOp::UniToBi, result);
    }
    return result;
}

uint16_t GraphBuilder::compile_cold_namespace(
    SymbolID op, TokenStream& ts, Scope& scope, TimeContext& ctx,
    Token op_tok) {
    if (op == sym.random_) {
        uint16_t lo = pool.make_const(0.0);
        uint16_t hi = pool.make_const(1.0);
        if (ts.peek().kind != TokenKind::RParen) {
            lo = compile_expr(ts, scope, ctx);
            if (lo == NODE_NONE) return NODE_NONE;
            if (ts.peek().kind == TokenKind::RParen) {
                hi = lo;
                lo = pool.make_const(0.0);
            } else {
                hi = compile_expr(ts, scope, ctx);
                if (hi == NODE_NONE) return NODE_NONE;
            }
        }
        if (ts.peek().kind != TokenKind::RParen || !is_const(lo) || !is_const(hi)) {
            return report_error_cat(
                DiagnosticCategory::Type, op_tok,
                "k/random needs zero, one, or two constant bounds",
                "Try: (k/random) or (k/random -1 1)");
        }
        const uint32_t nonce = cells.store_revision * 2654435761u;
        const Sample unit = static_cast<Sample>(nonce & 0x00ffffffu) /
                            static_cast<Sample>(0x01000000u);
        return pool.make_const(
            const_value(lo) + unit * (const_value(hi) - const_value(lo)));
    }

    uint16_t result = compile_form(op, ts, scope, ctx, op_tok);
    if (result == NODE_NONE) return NODE_NONE;
    if (!is_const(result)) {
        return report_error_cat(
            DiagnosticCategory::Type, op_tok,
            "This k/ form is not constant at evaluation time",
            "Use only literal inputs with k/, or remove the k/ prefix");
    }
    return result;
}

uint16_t GraphBuilder::compile_namespaced_form(
    const NamespacedOperator& resolved, TokenStream& ts, Scope& scope,
    TimeContext& ctx, Token op_tok) {
    if (resolved.name_space == OperatorNamespace::Malformed) {
        return report_error_cat(
            DiagnosticCategory::Syntax, op_tok,
            "A symbol can contain at most one namespace separator",
            "Use one namespace in the form ns/operator");
    }
    if (resolved.name_space == OperatorNamespace::Unknown) {
        return report_error_cat(
            DiagnosticCategory::UndefinedName, op_tok,
            "Unknown operator namespace",
            "Valid namespaces: n, r, u, b, lfo, blfo, osc, k, raw");
    }
    if (resolved.name_space == OperatorNamespace::Osc) {
        return report_error_cat(
            DiagnosticCategory::Boundary, op_tok,
            "Audio-rate osc/ nodes are top-level declarations",
            "Use osc/name at the top level, not inside an output expression");
    }
    if (!resolved.declaration ||
        !namespace_applies(resolved.name_space, *resolved.declaration)) {
        return report_error_cat(
            DiagnosticCategory::UndefinedName, op_tok,
            "This operator has no form under that namespace",
            "Choose a namespace offered for this operator");
    }

    const SymbolID base = resolved.base_symbol;
    if (resolved.name_space == OperatorNamespace::Lfo ||
        resolved.name_space == OperatorNamespace::BipolarLfo) {
        return compile_lfo_namespace(
            base, resolved.name_space == OperatorNamespace::BipolarLfo,
            ts, scope, ctx, op_tok);
    }
    if (resolved.name_space == OperatorNamespace::Cold) {
        return compile_cold_namespace(base, ts, scope, ctx, op_tok);
    }
    if (resolved.name_space == OperatorNamespace::Raw) {
        if (base == sym.sin_) return compile_unary_math(NodeOp::Sin, ts, scope, ctx);
        if (base == sym.cos_) return compile_unary_math(NodeOp::Cos, ts, scope, ctx);
        if (base == sym.bsin) return compile_unary_math(NodeOp::Sin, ts, scope, ctx);
        if (base == sym.bcos) return compile_unary_math(NodeOp::Cos, ts, scope, ctx);
        if (base == sym.saw) return compile_lfo_saw(ts, scope, ctx);
        if (base == sym.tri || base == sym.sqr || base == sym.pulse) {
            return compile_waveform(
                base, OperatorNamespace::Raw, ts, scope, ctx, op_tok);
        }
        return compile_form(base, ts, scope, ctx, op_tok);
    }

    if (resolved.declaration->regime == OperatorRegime::PureShaper ||
        ((resolved.name_space == OperatorNamespace::Normalized ||
          resolved.name_space == OperatorNamespace::Radians) &&
         (resolved.declaration->input_domain == OperatorInputDomain::Angle ||
          resolved.declaration->input_domain == OperatorInputDomain::Phase))) {
        return compile_waveform(base, resolved.name_space, ts, scope, ctx, op_tok);
    }

    uint16_t result = compile_form(base, ts, scope, ctx, op_tok);
    if (result == NODE_NONE) return NODE_NONE;
    if (resolved.name_space == OperatorNamespace::Unipolar &&
        resolved.declaration->output_range == OperatorOutputRange::Bipolar) {
        return pool.make_unary(NodeOp::BiToUni, result);
    }
    if (resolved.name_space == OperatorNamespace::Bipolar &&
        resolved.declaration->output_range == OperatorOutputRange::Unipolar) {
        return pool.make_unary(NodeOp::UniToBi, result);
    }
    return result;
}

uint16_t GraphBuilder::compile_form(SymbolID op, TokenStream& ts,
                                     Scope& scope, TimeContext& ctx, Token op_tok) {
    const NamespacedOperator resolved = resolve_namespaced_operator(op);
    if (resolved.name_space != OperatorNamespace::None) {
        return compile_namespaced_form(resolved, ts, scope, ctx, op_tok);
    }

    if (op == sym.sin_ || op == sym.cos_ || op == sym.bsin || op == sym.bcos ||
        op == sym.tri || op == sym.sqr || op == sym.saw || op == sym.pulse) {
        return compile_waveform(op, OperatorNamespace::None,
                                ts, scope, ctx, op_tok);
    }

    // 1. Side effects → compile-time error in signal context
    //    (compile_expr drains remaining tokens to RParen after we return)
    if (is_side_effect_form(op)) {
        return report_error_cat(DiagnosticCategory::Boundary, op_tok,
            "This can't be used inside an output expression",
            "Use it at the top level instead");
    }

    // 2. Table lookup — binary search in sorted form_table
    {
        uint16_t lo = 0, hi = form_table_count;
        while (lo < hi) {
            uint16_t mid = (lo + hi) / 2;
            if (form_table[mid].sym < op) lo = mid + 1;
            else hi = mid;
        }
        if (lo < form_table_count && form_table[lo].sym == op) {
            return (this->*form_table[lo].handler)(ts, scope, ctx);
        }
    }

    // 3. Variadic arithmetic (left-fold, not in table)
    if (is_arithmetic_op(op)) return compile_variadic_arithmetic(op, ts, scope, ctx);

    // 4. Comparison (binary, needs op-to-nodeop mapping)
    if (is_comparison_op(op)) return compile_comparison(op, ts, scope, ctx);

    // 5. Logic
    if (is_logic_op(op)) return compile_logic(op, ts, scope, ctx);

    // 6. Unary / binary / ternary math
    if (is_unary_math(op)) return compile_unary_math(unary_sym_to_op(op), ts, scope, ctx);

    if (is_binary_math(op)) {
        NodeOp nop = NodeOp::Expt;
        bool swap_args = false;
        if (op == sym.pow_)  { nop = NodeOp::Expt; swap_args = true; } // (pow a b) = b^a
        if (op == sym.expt)  nop = NodeOp::Expt;
        if (op == sym.mod_)  nop = NodeOp::Mod;
        if (swap_args)
            return compile_binary_math_swapped(nop, ts, scope, ctx);
        return compile_binary_math(nop, ts, scope, ctx);
    }

    if (is_ternary_math(op)) {
        NodeOp nop = NodeOp::Clamp;
        if (op == sym.clamp) nop = NodeOp::Clamp;
        if (op == sym.lerp)  nop = NodeOp::Lerp;
        if (op == sym.scale) nop = NodeOp::Scale;
        return compile_ternary_math(nop, ts, scope, ctx);
    }

    // 7. Special forms with non-standard signatures
    if (op == sym.gates || op == sym.trigs) return compile_gates(op, ts, scope, ctx);

    if (op == sym.fn || op == sym.lambda) return compile_lambda(ts, scope, ctx);

    if (op == sym.quote) {
        return report_error_cat(DiagnosticCategory::Boundary, op_tok,
            "'quote' can't be used inside an output expression",
            "Use a literal vector instead: [1 0 1 0]");
    }

    if (op == sym.input) {
        uint16_t arg = compile_expr(ts, scope, ctx);
        if (arg == NODE_NONE) return NODE_NONE;
        if (is_const(arg)) {
            uint16_t ch = (uint16_t)const_value(arg);
            return pool.make_input_load(ch);
        }
        return report_error_cat(DiagnosticCategory::Type, op_tok,
            "input channel must be a constant",
            "Try: (input 0) or (input 1)");
    }

    // 8. User-defined function call (fallback)
    return compile_call(op, ts, scope, ctx, op_tok);
}

// ── Time Transforms ─────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_fast(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t factor = compile_expr(ts, scope, ctx);
    if (factor == NODE_NONE) return NODE_NONE;
    TimeContext inner = ctx;
    inner.t_node = pool.make_binop(NodeOp::Mul, ctx.t_node, factor);
    return compile_expr(ts, scope, inner);
}

uint16_t GraphBuilder::compile_slow(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t factor = compile_expr(ts, scope, ctx);
    if (factor == NODE_NONE) return NODE_NONE;
    TimeContext inner = ctx;
    inner.t_node = pool.make_binop(NodeOp::Div, ctx.t_node, factor);
    return compile_expr(ts, scope, inner);
}

uint16_t GraphBuilder::compile_offset(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t amount = compile_expr(ts, scope, ctx);
    if (amount == NODE_NONE) return NODE_NONE;
    TimeContext inner = ctx;
    inner.t_node = pool.make_binop(NodeOp::Add, ctx.t_node, amount);
    return compile_expr(ts, scope, inner);
}

// (shift k expr): offset time by k bars, so (shift 0.25 bar) equals
// (frac (+ bar 0.25)). Use offset for a shift in seconds.
uint16_t GraphBuilder::compile_shift(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t bars = compile_expr(ts, scope, ctx);
    if (bars == NODE_NONE) return NODE_NONE;
    uint16_t bpm = pool.make_cell_load(sym.bpm);
    uint16_t bpb = pool.make_cell_load(sym.beats_per_bar);
    uint16_t bar_dur = pool.make_binop(NodeOp::Mul,
                           pool.make_binop(NodeOp::Div, pool.make_const(60.0), bpm), bpb);
    TimeContext inner = ctx;
    inner.t_node = pool.make_binop(NodeOp::Add, ctx.t_node,
                       pool.make_binop(NodeOp::Mul, bars, bar_dur));
    return compile_expr(ts, scope, inner);
}

uint16_t GraphBuilder::compile_loop_at(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t duration = compile_expr(ts, scope, ctx);
    if (duration == NODE_NONE) return NODE_NONE;
    TimeContext inner = ctx;
    inner.t_node = pool.make_binop(NodeOp::Mod, ctx.t_node, duration);
    return compile_expr(ts, scope, inner);
}

uint16_t GraphBuilder::compile_eval_at_time(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t time_node = compile_expr(ts, scope, ctx);
    if (time_node == NODE_NONE) return NODE_NONE;
    TimeContext inner = ctx;
    inner.t_node = time_node;
    return compile_expr(ts, scope, inner);
}

uint16_t GraphBuilder::compile_rate_as(TokenStream& ts, Scope& scope,
                                       TimeContext& ctx) {
    uint16_t rate = compile_expr(ts, scope, ctx);
    if (rate == NODE_NONE) return NODE_NONE;

    // The clock and all compiler-owned state introduced inside the body share
    // one lexical delta. Named defstate cells remain external state reads.
    uint16_t slot = resolve_or_alloc(0, ResourceKind::LocalClock, 0, 0.0);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t local_dt = pool.make_binop(NodeOp::Mul, rate, ctx.dt_node);
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, local_dt);
    pool.state_update_roots[slot] = updated;

    TimeContext inner = ctx;
    inner.t_node = state_load;
    inner.dt_node = local_dt;
    return compile_expr(ts, scope, inner);
}

// ── Output Feedback ────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_prev(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    (void)scope;
    (void)ctx;
    if (ts.pos >= ts.count || ts.tokens[ts.pos].kind != TokenKind::Symbol) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            ts.pos > 0 ? ts.tokens[ts.pos - 1].span_start : 0,
            ts.pos > 0 ? ts.tokens[ts.pos - 1].span_len : 0,
            "(prev) needs an output name like a1, d1, etc.",
            "(prev a1)");
    }
    Token sym_tok = ts.consume();
    SymbolID sym_id = sym_tok.symbol;

    if (!is_output_symbol(sym_id)) {
        return report_error_cat(DiagnosticCategory::Type, sym_tok,
            "(prev) argument must be an output name (a1-a8, d1-d8, s1-s8)",
            "(prev a1)");
    }

    uint16_t idx = resolve_output_index(sym_id);
    return pool.make_prev_output_load(idx);
}

// ── Control Flow ────────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_if(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t cond = compile_expr(ts, scope, ctx);
    if (cond == NODE_NONE) return NODE_NONE;
    uint16_t then_val = compile_expr(ts, scope, ctx);
    if (then_val == NODE_NONE) return NODE_NONE;
    uint16_t else_val = pool.make_const(0.0);
    if (ts.peek().kind != TokenKind::RParen) {
        else_val = compile_expr(ts, scope, ctx);
        if (else_val == NODE_NONE) return NODE_NONE;
    }
    return pool.make_select(cond, then_val, else_val);
}

uint16_t GraphBuilder::compile_let(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (let [name1 val1 name2 val2 ...] body)
    // or (let ((name1 val1) (name2 val2) ...) body)
    Scope inner = {};
    inner.parent = &scope;

    Token tok = ts.peek();
    if (tok.kind == TokenKind::LBracket) {
        ts.consume(); // eat '['
        while (ts.peek().kind != TokenKind::RBracket && !ts.at_end()) {
            Token name_tok = ts.consume();
            if (name_tok.kind != TokenKind::Symbol) {
                return report_error_cat(DiagnosticCategory::Syntax, name_tok,
                                        "Expected a name in let binding",
                                        "Try: (let [x 1 y 2] (+ x y))");
            }
            uint16_t val = compile_expr(ts, inner, ctx);
            if (!inner.bind(name_tok.symbol, val)) {
                return report_error_cat(DiagnosticCategory::Overflow, name_tok,
                    "Too many let bindings in one form (limit 32)",
                    "Split into nested let forms or reduce the number of bindings");
            }
        }
        ts.expect(TokenKind::RBracket);
    } else if (tok.kind == TokenKind::LParen) {
        ts.consume(); // eat '('
        // Detect flat vs nested binding format:
        // Flat:   (let (x 1 y 2) body)     — first element is a symbol, second is NOT '('
        // Nested: (let ((x 1) (y 2)) body) — first element is '('
        Token first = ts.peek();
        if (first.kind == TokenKind::Symbol) {
            // Flat binding list: (name1 val1 name2 val2 ...)
            while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
                Token name_tok = ts.consume();
                if (name_tok.kind != TokenKind::Symbol) {
                    return report_error_cat(DiagnosticCategory::Syntax, name_tok,
                                            "Expected a name in let binding",
                                            "Try: (let (x 1 y 2) (+ x y))");
                }
                uint16_t val = compile_expr(ts, inner, ctx);
                if (!inner.bind(name_tok.symbol, val)) {
                    return report_error_cat(DiagnosticCategory::Overflow, name_tok,
                        "Too many let bindings in one form (limit 32)",
                        "Split into nested let forms or reduce the number of bindings");
                }
            }
        } else {
            // Nested binding list: ((name1 val1) (name2 val2) ...)
            while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
                ts.expect(TokenKind::LParen);
                Token name_tok = ts.consume();
                if (name_tok.kind != TokenKind::Symbol) {
                    return report_error_cat(DiagnosticCategory::Syntax, name_tok,
                                            "Expected a name in let binding",
                                            "Try: (let ((x 1) (y 2)) (+ x y))");
                }
                uint16_t val = compile_expr(ts, inner, ctx);
                if (!inner.bind(name_tok.symbol, val)) {
                    return report_error_cat(DiagnosticCategory::Overflow, name_tok,
                        "Too many let bindings in one form (limit 32)",
                        "Split into nested let forms or reduce the number of bindings");
                }
                ts.expect(TokenKind::RParen);
            }
        }
        ts.expect(TokenKind::RParen);
    }

    // Compile body expressions, return last
    uint16_t result = pool.make_const(0.0);
    while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
        result = compile_expr(ts, inner, ctx);
    }
    return result;
}

uint16_t GraphBuilder::compile_do(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t result = pool.make_const(0.0);
    while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
        result = compile_expr(ts, scope, ctx);
    }
    return result;
}

uint16_t GraphBuilder::compile_for(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (for var collection body)
    Token var_tok = ts.consume();
    if (var_tok.kind != TokenKind::Symbol) {
        return report_error_cat(DiagnosticCategory::Syntax, var_tok,
                                "'for' needs a variable name",
                                "Try: (for x [1 2 3] (* x 2))");
    }
    SymbolID var = var_tok.symbol;

    Collection col = resolve_collection(ts, scope, ctx);

    uint16_t body_start = ts.pos;

    if (!col.ok) {
        // Skip past body
        skip_form(ts);
        return report_error_cat(DiagnosticCategory::Type, var_tok,
            "for's collection couldn't be resolved at compile time",
            "Try using a literal vector: (for x [1 2 3 4] body)");
    }

    if (col.count == 0) {
        skip_form(ts);
        return pool.make_const(0.0);
    }

    uint16_t result = pool.make_const(0.0);
    for (uint16_t i = 0; i < col.count; i++) {
        Scope iter_scope = {};
        iter_scope.parent = &scope;
        iter_scope.bind(var, col.element_nodes[i]);

        ts.rewind(body_start);
        result = compile_expr(ts, iter_scope, ctx);
    }

    return result;
}

uint16_t GraphBuilder::compile_while_gate(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (while cond body) — returns body when cond is true, 0.0 when false
    uint16_t cond = compile_expr(ts, scope, ctx);
    if (cond == NODE_NONE) return NODE_NONE;
    uint16_t value = compile_expr(ts, scope, ctx);
    if (value == NODE_NONE) return NODE_NONE;
    return pool.make_select(cond, value, pool.make_const(0.0));
}

uint16_t GraphBuilder::compile_lambda(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    (void)ts;
    (void)scope;
    (void)ctx;
    // Lambda in signal context is not supported as a value
    // but if immediately applied, could work. For now, error.
    return report_error_at_cat(DiagnosticCategory::Boundary, 0, 0,
        "Lambda expressions can't be used directly in outputs",
        "Define the function with 'defn' and call it by name");
}

// ── User-defined function call ──────────────────────────────────────────────

uint16_t GraphBuilder::compile_call(SymbolID fn_sym, TokenStream& ts,
                                     Scope& scope, TimeContext& ctx, Token op_tok) {
    if (fn_sym >= MAX_CELLS) {
        return report_error_with_fuzzy_match(fn_sym, op_tok.span_start, op_tok.span_len);
    }

    const Cell& cell = cells.cells[fn_sym];
    if (cell.kind != CellKind::Callable) {
        return report_error_with_fuzzy_match(fn_sym, op_tok.span_start, op_tok.span_len);
    }

    const CallableInfo& info = cells.callables[fn_sym];
    add_dependency(fn_sym);

    // Recursion guard — detects both direct and mutual recursion
    if (is_in_inline_stack(fn_sym)) {
        return report_error(op_tok,
            "This function calls itself — recursive functions can't be used in outputs",
            "Try using 'for' over a fixed collection instead");
    }
    // Depth limit safety net — catches unbounded inlining chains
    if (inline_depth >= MAX_INLINE_DEPTH) {
        return report_error(op_tok,
            "Function call chain is too deep",
            "Simplify by reducing the number of nested function calls");
    }
    // Compile arguments in the caller's context.  The inline stack tracks
    // callable bodies, not call-site argument expressions: (f (f x)) is a
    // nested argument call, not recursion in f's body.
    uint16_t arg_nodes[MAX_CALLABLE_PARAMS];
    uint8_t arg_count = 0;
    while (ts.peek().kind != TokenKind::RParen && arg_count < info.param_count && !ts.at_end()) {
        uint16_t arg = compile_expr(ts, scope, ctx);
        if (arg == NODE_NONE) {
            return NODE_NONE;
        }
        arg_nodes[arg_count++] = arg;
    }

    if (arg_count != info.param_count) {
        return report_error_cat(DiagnosticCategory::Arity, op_tok,
            "Wrong number of arguments",
            "Check the function definition");
    }

    // Check for too many arguments (extras not consumed by the loop)
    if (ts.peek().kind != TokenKind::RParen) {
        return report_error_cat(DiagnosticCategory::Arity, op_tok,
            "Too many arguments",
            "Check the function definition");
    }

    // Keep the callee on the stack only while compiling its body.  A call to
    // the same function from the body is true recursion and must be rejected.
    push_inline_stack(fn_sym);

    // Create local scope with param bindings
    Scope inner_scope = {};
    inner_scope.parent = &scope;
    for (uint8_t i = 0; i < arg_count; i++) {
        inner_scope.bind(info.params[i], arg_nodes[i]);
    }

    // Tokenize callable body from source arena
    const char* body_src = source.read(info.source_offset);
    if (!body_src) {
        pop_inline_stack();
        return pool.make_const(0.0);
    }

    ParsedProgram body_program;
    body_program.parse(body_src, info.source_length);
    if (!body_program.ok()) {
        pop_inline_stack();
        return report_error_at_cat(
            DiagnosticCategory::Syntax, op_tok.span_start, op_tok.span_len,
            "Stored function body could not be parsed",
            "Redefine this function with valid source");
    }

    uint16_t result = compile_expr(body_program.stream, inner_scope, ctx);
    pop_inline_stack();
    return result;
}

// ── Arithmetic ──────────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_variadic_arithmetic(SymbolID op, TokenStream& ts,
                                                    Scope& scope, TimeContext& ctx) {
    NodeOp nop = arithmetic_sym_to_op(op);

    // Nullary forms: (+) → 0, (*) → 1
    if (ts.peek().kind == TokenKind::RParen) {
        if (nop == NodeOp::Add) return pool.make_const(0.0);
        if (nop == NodeOp::Mul) return pool.make_const(1.0);
        // (- ) and (/ ) with no args are errors
        return report_error_at(0, 0, "This operator needs at least one argument",
                               "Try: (+ 1 2) or (* 3 4)");
    }

    // First argument
    uint16_t result = compile_expr(ts, scope, ctx);
    if (result == NODE_NONE) return NODE_NONE;

    // Handle unary minus: (- x) → negate
    if (ts.peek().kind == TokenKind::RParen && nop == NodeOp::Sub) {
        return pool.make_unary(NodeOp::Neg, result);
    }

    // Handle unary division: (/ x) → (/ 1 x)
    if (ts.peek().kind == TokenKind::RParen && nop == NodeOp::Div) {
        return pool.make_binop(NodeOp::Div, pool.make_const(1.0), result);
    }

    // `%` is a remainder operator, not an identity or unary transform.  The
    // historical unary form returned its argument unchanged, which made a
    // missing operand silently look successful.  Require a divisor.
    if (ts.peek().kind == TokenKind::RParen && nop == NodeOp::Mod) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "'%' needs at least 2 values",
            "Try: (% 7 3)");
    }

    // Left-fold remaining arguments
    while (ts.peek().kind != TokenKind::RParen && !ts.at_end()) {
        uint16_t rhs = compile_expr(ts, scope, ctx);
        result = pool.make_binop(nop, result, rhs);
    }

    return result;
}

uint16_t GraphBuilder::compile_comparison(SymbolID op, TokenStream& ts,
                                           Scope& scope, TimeContext& ctx) {
    NodeOp nop = comparison_sym_to_op(op);
    uint16_t a = compile_expr(ts, scope, ctx);
    uint16_t b = compile_expr(ts, scope, ctx);
    return pool.make_binop(nop, a, b);
}

uint16_t GraphBuilder::compile_logic(SymbolID op, TokenStream& ts,
                                      Scope& scope, TimeContext& ctx) {
    if (op == sym.not_) {
        uint16_t a = compile_expr(ts, scope, ctx);
        return pool.make_unary(NodeOp::Not, a);
    }
    NodeOp nop = (op == sym.and_) ? NodeOp::And : NodeOp::Or;
    uint16_t a = compile_expr(ts, scope, ctx);
    uint16_t b = compile_expr(ts, scope, ctx);
    return pool.make_binop(nop, a, b);
}

uint16_t GraphBuilder::compile_unary_math(NodeOp op, TokenStream& ts,
                                           Scope& scope, TimeContext& ctx) {
    // Arity check: needs exactly 1 argument
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 1 value",
            "Try giving it an argument, like (sin beat)");
    }
    uint16_t a = compile_expr(ts, scope, ctx);
    if (a == NODE_NONE) return NODE_NONE;
    // Check for extra arguments
    if (ts.peek().kind != TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            ts.peek().span_start, ts.peek().span_len,
            "This function takes 1 value, but got more",
            "Remove the extra arguments");
    }
    return pool.make_unary(op, a);
}

uint16_t GraphBuilder::compile_binary_math(NodeOp op, TokenStream& ts,
                                            Scope& scope, TimeContext& ctx) {
    // Arity check: needs exactly 2 arguments
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 2 values",
            "Try: (pow 2 3) or (mod 10 3)");
    }
    uint16_t a = compile_expr(ts, scope, ctx);
    if (a == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 2 values, but only got 1",
            "Add another argument");
    }
    uint16_t b = compile_expr(ts, scope, ctx);
    return pool.make_binop(op, a, b);
}

uint16_t GraphBuilder::compile_binary_math_swapped(NodeOp op, TokenStream& ts,
                                            Scope& scope, TimeContext& ctx) {
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 2 values",
            "Try: (pow 2 10) — computes 10 raised to 2");
    }
    uint16_t a = compile_expr(ts, scope, ctx);
    if (a == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 2 values, but only got 1",
            "Add another argument");
    }
    uint16_t b = compile_expr(ts, scope, ctx);
    return pool.make_binop(op, b, a);
}

uint16_t GraphBuilder::compile_ternary_math(NodeOp op, TokenStream& ts,
                                             Scope& scope, TimeContext& ctx) {
    // Arity check: needs exactly 3 arguments
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 3 values",
            "Try: (clamp value low high) or (lerp a b t)");
    }
    uint16_t a = compile_expr(ts, scope, ctx);
    if (a == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 3 values, but got fewer",
            "Make sure you provide all 3 arguments");
    }
    uint16_t b = compile_expr(ts, scope, ctx);
    if (b == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "This function needs 3 values, but only got 2",
            "Add the third argument");
    }
    uint16_t c = compile_expr(ts, scope, ctx);
    return pool.make_ternary(op, a, b, c);
}

// ── Domain-Specific Signal Functions ────────────────────────────────────────

uint16_t GraphBuilder::compile_step(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    DataRef data = resolve_data_table(ts, scope, ctx);
    if (!data.ok) return NODE_NONE;

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    uint16_t len = pool.make_const((Sample)data.length);
    uint16_t scaled = pool.make_binop(NodeOp::Mul, phase, len);
    uint16_t idx = pool.make_unary(NodeOp::Floor, scaled);
    Node n;
    n.op = NodeOp::VecIndex;
    n.input_a = idx;
    n.imm = (Sample)data.table_id;
    n.flags = 0;
    return pool.intern_node(n);
}

uint16_t GraphBuilder::compile_gates(SymbolID op, TokenStream& ts,
                                      Scope& scope, TimeContext& ctx) {
    // (gates data)              — width=0.5, phase=beat
    // (gates data phase)        — width=0.5
    // (gates data width phase)  — explicit width (duty cycle 0-1)
    DataRef data = resolve_data_table(ts, scope, ctx);
    if (!data.ok) return NODE_NONE;

    uint16_t width;
    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        uint16_t arg2 = compile_expr(ts, scope, ctx);
        if (ts.peek().kind != TokenKind::RParen) {
            // 3 args: (gates data width phase)
            width = arg2;
            phase = compile_expr(ts, scope, ctx);
        } else {
            // 2 args: (gates data phase)
            width = pool.make_const(0.5);
            phase = arg2;
        }
    } else {
        width = pool.make_const(0.5);
        phase = expand_beat(ctx);
    }

    uint16_t len = pool.make_const((Sample)data.length);
    uint16_t scaled = pool.make_binop(NodeOp::Mul, phase, len);
    uint16_t idx = pool.make_unary(NodeOp::Floor, scaled);
    Node vec_node;
    vec_node.op = NodeOp::VecIndex;
    vec_node.input_a = idx;
    vec_node.imm = (Sample)data.table_id;
    vec_node.flags = 0;
    uint16_t raw = pool.intern_node(vec_node);

    if (op == sym.trigs) {
        // trigs: value > 0 (no width — instantaneous trigger)
        return pool.make_binop(NodeOp::CmpGt, raw, pool.make_const(0.0));
    }

    // gates: on when value > 0 AND fractional phase within step < width
    uint16_t is_on = pool.make_binop(NodeOp::CmpGt, raw, pool.make_const(0.0));
    uint16_t frac = pool.make_binop(NodeOp::Sub, scaled, idx);
    uint16_t in_width = pool.make_binop(NodeOp::CmpLt, frac, width);
    return pool.make_binop(NodeOp::Mul, is_on, in_width);
}

uint16_t GraphBuilder::compile_euclid(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (euclid N K phasor)
    // (euclid N K pulse-width phasor)
    // (euclid N K pulse-width rotation phasor)
    // N = total steps, K = hits. The driving phasor is always final and is
    // wrapped into [0, 1). Rotation follows the historical engine convention:
    // positive values rotate the pattern to the right by whole steps.
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "euclid needs total steps, hits, and a final phasor",
            "Try: (euclid 8 3 beat)");
    }
    uint16_t total = compile_expr(ts, scope, ctx);
    if (total == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "euclid needs a number of hits and a final phasor",
            "Try: (euclid 8 3 beat)");
    }
    uint16_t active = compile_expr(ts, scope, ctx);
    if (active == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "euclid needs a final phasor argument",
            "Try: (euclid 8 3 beat)");
    }

    uint16_t pulse_width = pool.make_const(0.5);
    uint16_t rotation = pool.make_const(0.0);
    uint16_t phase = NODE_NONE;
    uint16_t arg3 = compile_expr(ts, scope, ctx);
    if (arg3 == NODE_NONE) return NODE_NONE;
    if (ts.peek().kind == TokenKind::RParen) {
        phase = arg3;
    } else {
        uint16_t arg4 = compile_expr(ts, scope, ctx);
        if (arg4 == NODE_NONE) return NODE_NONE;
        pulse_width = arg3;
        if (ts.peek().kind == TokenKind::RParen) {
            phase = arg4;
        } else {
            rotation = arg4;
            phase = compile_expr(ts, scope, ctx);
        }
    }
    if (phase == NODE_NONE) return NODE_NONE;

    // Wrap the phasor so patterns keep cycling when it runs outside [0, 1).
    uint16_t wrapped = pool.make_unary(NodeOp::Frac, phase);

    // scaled = phase * total
    uint16_t scaled = pool.make_binop(NodeOp::Mul, wrapped, total);

    // step_idx = min(floor(scaled), total - 1)  — clamp for float edge cases
    uint16_t floored = pool.make_unary(NodeOp::Floor, scaled);
    uint16_t max_idx = pool.make_binop(NodeOp::Sub, total, pool.make_const(1.0));
    uint16_t step_idx = pool.make_binop(NodeOp::Min, floored, max_idx);

    // rem = scaled - step_idx  (fractional position within current step)
    uint16_t rem = pool.make_binop(NodeOp::Sub, scaled, step_idx);

    // rotated_step = (step - floor(rotation)) mod total, kept non-negative
    // for any rotation (negative, or larger than total).
    uint16_t shifted_step = pool.make_binop(
        NodeOp::Sub, step_idx, pool.make_unary(NodeOp::Floor, rotation));
    uint16_t wraps = pool.make_unary(NodeOp::Floor,
        pool.make_binop(NodeOp::Div, shifted_step, total));
    uint16_t rotated_step = pool.make_binop(
        NodeOp::Sub, shifted_step, pool.make_binop(NodeOp::Mul, wraps, total));

    // idx = (rotated_step * active) % total
    uint16_t product = pool.make_binop(NodeOp::Mul, rotated_step, active);
    uint16_t idx = pool.make_binop(NodeOp::Mod, product, total);

    // hit = idx < active
    uint16_t hit = pool.make_binop(NodeOp::CmpLt, idx, active);

    // gate = rem < pulse_width
    uint16_t gate = pool.make_binop(NodeOp::CmpLt, rem, pulse_width);

    // result = hit ? gate : 0
    return pool.make_select(hit, gate, pool.make_const(0.0));
}

uint16_t GraphBuilder::compile_fm(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (fm carrier modulator index phasor)
    //
    // Slow two-operator FM function generator, after the MEMLNaut
    // Elysiamorfs FMPatternGen pair (feedback fixed at 0):
    //   mod = sin(2pi * frac(phasor * modulator))
    //   out = sin(2pi * frac(phasor * carrier + index * mod))
    // carrier and modulator are cycles per phasor period; index is the
    // modulation depth in cycles. The bare form returns [0, 1] (as
    // Elysiamorfs sends it); b/fm returns [-1, 1]. Pure: no state, so it
    // composes with time warps and can be visualised ahead of time.
    // With non-integer ratios the output resets when the phasor wraps,
    // matching the original's wrapped bar phasor.
    static const char* const kFmUsage = "Try: (fm 0.1 0.2 2 bar)";
    static const char* const kFmArity =
        "fm needs four values: carrier ratio, modulator ratio, index, and a final phasor";

    uint16_t args[4];
    for (int i = 0; i < 4; ++i) {
        if (ts.peek().kind == TokenKind::RParen) {
            return report_error_at_cat(DiagnosticCategory::Arity,
                0, 0, kFmArity, kFmUsage);
        }
        args[i] = compile_expr(ts, scope, ctx);
        if (args[i] == NODE_NONE) return NODE_NONE;
    }
    if (ts.peek().kind != TokenKind::RParen) {
        return report_error_at_cat(DiagnosticCategory::Arity,
            0, 0, "fm got more values than expected", kFmUsage);
    }
    const uint16_t carrier = args[0];
    const uint16_t modulator = args[1];
    const uint16_t index = args[2];
    const uint16_t phase = args[3];

    constexpr Sample FULL_TURN_RADIANS = 6.28318530717958647692;
    const uint16_t two_pi = pool.make_const(FULL_TURN_RADIANS);

    // Wrap each operator's phase to [0, 1) before scaling to radians, so the
    // sin argument stays small (float precision on the RP2040).
    uint16_t mod_turns = pool.make_unary(NodeOp::Frac,
        pool.make_binop(NodeOp::Mul, phase, modulator));
    uint16_t mod_out = pool.make_unary(NodeOp::Sin,
        pool.make_binop(NodeOp::Mul, mod_turns, two_pi));

    uint16_t car_turns = pool.make_unary(NodeOp::Frac,
        pool.make_binop(NodeOp::Add,
            pool.make_binop(NodeOp::Mul, phase, carrier),
            pool.make_binop(NodeOp::Mul, index, mod_out)));
    uint16_t car_out = pool.make_unary(NodeOp::Sin,
        pool.make_binop(NodeOp::Mul, car_turns, two_pi));

    return pool.make_unary(NodeOp::BiToUni, car_out);
}

uint16_t GraphBuilder::compile_seq(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (seq data phase) — same as step
    return compile_step(ts, scope, ctx);
}

uint16_t GraphBuilder::compile_interp(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    DataRef data = resolve_data_table(ts, scope, ctx);
    if (!data.ok) return NODE_NONE;

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    Node n;
    n.op = NodeOp::VecLerp;
    n.input_a = phase;
    n.imm = (Sample)data.table_id;
    n.flags = 0;
    return pool.intern_node(n);
}

uint16_t GraphBuilder::compile_dm(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (dm condition default value)
    uint16_t cond = compile_expr(ts, scope, ctx);
    uint16_t default_val = compile_expr(ts, scope, ctx);
    uint16_t value = compile_expr(ts, scope, ctx);
    uint16_t is_true = pool.make_binop(NodeOp::CmpGt, cond, pool.make_const(0.0));
    return pool.make_select(is_true, value, default_val);
}

uint16_t GraphBuilder::compile_gatesw(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (gatesw data phase) — gate with width encoding
    // Pattern values 1-9 control pulse width (value/9.0). Output is binary.
    DataRef data = resolve_data_table(ts, scope, ctx);
    if (!data.ok) return NODE_NONE;

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    uint16_t len = pool.make_const((Sample)data.length);
    uint16_t scaled = pool.make_binop(NodeOp::Mul, phase, len);
    uint16_t idx = pool.make_unary(NodeOp::Floor, scaled);

    // Read pattern value via VecIndex
    Node vec_node;
    vec_node.op = NodeOp::VecIndex;
    vec_node.input_a = idx;
    vec_node.input_b = NODE_NONE;
    vec_node.input_c = NODE_NONE;
    vec_node.imm = (Sample)data.table_id;
    vec_node.flags = 0;
    uint16_t raw = pool.intern_node(vec_node);

    // Width = value / 9.0
    uint16_t width = pool.make_binop(NodeOp::Div, raw, pool.make_const(9.0));

    // Fractional phase within step
    uint16_t frac_phase = pool.make_binop(NodeOp::Sub, scaled, idx);

    // Output: 1 if frac_phase < width, 0 otherwise
    return pool.make_binop(NodeOp::CmpLt, frac_phase, width);
}

// ── Ratio-Rhythm Functions ──────────────────────────────────────────────────

// Helper: resolve a data table and read its raw constant values.
// Computes cumulative normalized boundaries into out_cum.
static bool resolve_ratio_table(GraphBuilder& gb, TokenStream& ts, Scope& scope,
                                 TimeContext& ctx, Sample* out_values, Sample* out_cum,
                                 uint16_t& out_count, Sample& out_total) {
    auto data = gb.resolve_data_table(ts, scope, ctx);
    if (!data.ok || data.length == 0) return false;

    uint16_t len = 0;
    const Sample* raw = gb.cells.get_data_table(data.table_id, len);
    if (!raw || len == 0) return false;

    out_count = len;
    out_total = 0.0;
    for (uint16_t i = 0; i < len; i++) {
        out_values[i] = raw[i];
        out_total += raw[i];
    }
    if (out_total == 0.0) return false;

    Sample acc = 0.0;
    for (uint16_t i = 0; i < len; i++) {
        acc += out_values[i];
        out_cum[i] = acc / out_total;
    }
    return true;
}

uint16_t GraphBuilder::compile_ridx(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (ridx ratios phase)
    // Returns index / ratios.size() (normalized index of current subdivision)
    Sample values[64], cum[64];
    uint16_t count = 0;
    Sample total = 0.0;

    if (!resolve_ratio_table(*this, ts, scope, ctx, values, cum, count, total)) {
        return report_error_at_cat(DiagnosticCategory::Arity, 0, 0,
            "ridx needs a non-empty ratio vector",
            "Try: (ridx [1 2 1] beat)");
    }

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    // Build nested Select chain:
    //   if (phase <= cum[0]) => 0/N
    //   elif (phase <= cum[1]) => 1/N
    //   else => (N-1)/N
    Sample n = (Sample)count;
    uint16_t result = pool.make_const((Sample)(count - 1) / n);

    for (int i = (int)count - 2; i >= 0; i--) {
        uint16_t boundary = pool.make_const(cum[i]);
        uint16_t cmp = pool.make_binop(NodeOp::CmpLe, phase, boundary);
        uint16_t this_val = pool.make_const((Sample)i / n);
        result = pool.make_select(cmp, this_val, result);
    }

    return result;
}

uint16_t GraphBuilder::compile_rstep(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (rstep ratios phase)
    // Returns lastAccumulatedSum / ratioSum (normalized start of current subdivision)
    Sample values[64], cum[64];
    uint16_t count = 0;
    Sample total = 0.0;

    if (!resolve_ratio_table(*this, ts, scope, ctx, values, cum, count, total)) {
        return report_error_at_cat(DiagnosticCategory::Arity, 0, 0,
            "rstep needs a non-empty ratio vector",
            "Try: (rstep [1 2 1] beat)");
    }

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    // Build nested Select chain:
    //   if (phase <= cum[0]) => 0.0
    //   elif (phase <= cum[1]) => cum[0]
    //   else => cum[N-2]
    uint16_t result = pool.make_const(count >= 2 ? cum[count - 2] : 0.0);

    for (int i = (int)count - 2; i >= 0; i--) {
        uint16_t boundary = pool.make_const(cum[i]);
        uint16_t cmp = pool.make_binop(NodeOp::CmpLe, phase, boundary);
        Sample start_val = (i == 0) ? 0.0 : cum[i - 1];
        uint16_t this_val = pool.make_const(start_val);
        result = pool.make_select(cmp, this_val, result);
    }

    return result;
}

uint16_t GraphBuilder::compile_rpulse(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (rpulse ratios pulseWidth phase)
    // Within current subdivision, compute local beat phase and compare to pulseWidth.
    Sample values[64], cum[64];
    uint16_t count = 0;
    Sample total = 0.0;

    if (!resolve_ratio_table(*this, ts, scope, ctx, values, cum, count, total)) {
        return report_error_at_cat(DiagnosticCategory::Arity, 0, 0,
            "rpulse needs a non-empty ratio vector",
            "Try: (rpulse [1 2 1] 0.5 beat)");
    }

    uint16_t pulse_width = compile_expr(ts, scope, ctx);

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    // For each subdivision [start, end):
    //   local_phase = (phase - start) / (end - start)
    //   hit = local_phase <= pulseWidth
    auto make_local_pulse = [&](int i) -> uint16_t {
        Sample start = (i == 0) ? 0.0 : cum[i - 1];
        Sample end = cum[i];
        Sample width = end - start;
        if (width <= 0.0) return pool.make_const(0.0);
        uint16_t offset_phase = pool.make_binop(NodeOp::Sub, phase, pool.make_const(start));
        uint16_t local_phase = pool.make_binop(NodeOp::Div, offset_phase, pool.make_const(width));
        return pool.make_binop(NodeOp::CmpLe, local_phase, pulse_width);
    };

    uint16_t result = make_local_pulse(count - 1);
    for (int i = (int)count - 2; i >= 0; i--) {
        uint16_t boundary = pool.make_const(cum[i]);
        uint16_t cmp = pool.make_binop(NodeOp::CmpLe, phase, boundary);
        uint16_t this_val = make_local_pulse(i);
        result = pool.make_select(cmp, this_val, result);
    }

    return result;
}

uint16_t GraphBuilder::compile_rwarp(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (rwarp ratios phase)
    // Remap phase through ratio boundaries to uniform spacing.
    // output = (index + beatPhase) / N
    Sample values[64], cum[64];
    uint16_t count = 0;
    Sample total = 0.0;

    if (!resolve_ratio_table(*this, ts, scope, ctx, values, cum, count, total)) {
        return report_error_at_cat(DiagnosticCategory::Arity, 0, 0,
            "rwarp needs a non-empty ratio vector",
            "Try: (rwarp [1 2 1] beat)");
    }

    uint16_t phase;
    if (ts.peek().kind != TokenKind::RParen) {
        phase = compile_expr(ts, scope, ctx);
    } else {
        phase = expand_beat(ctx);
    }

    Sample n = (Sample)count;
    Sample iw = 1.0 / n;

    auto make_warped = [&](int i) -> uint16_t {
        Sample start = (i == 0) ? 0.0 : cum[i - 1];
        Sample end = cum[i];
        Sample width = end - start;
        if (width <= 0.0) return pool.make_const((Sample)i * iw);
        uint16_t offset_phase = pool.make_binop(NodeOp::Sub, phase, pool.make_const(start));
        uint16_t local_phase = pool.make_binop(NodeOp::Div, offset_phase, pool.make_const(width));
        uint16_t idx_plus_local = pool.make_binop(NodeOp::Add, pool.make_const((Sample)i), local_phase);
        return pool.make_binop(NodeOp::Mul, idx_plus_local, pool.make_const(iw));
    };

    uint16_t result = make_warped(count - 1);
    for (int i = (int)count - 2; i >= 0; i--) {
        uint16_t boundary = pool.make_const(cum[i]);
        uint16_t cmp = pool.make_binop(NodeOp::CmpLe, phase, boundary);
        uint16_t this_val = make_warped(i);
        result = pool.make_select(cmp, this_val, result);
    }

    return result;
}

// ── State Functions ─────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_integrate(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (integrate rate_expr [:id <id>])
    // Allocates a state slot, builds update graph: state + rate * dt
    // Returns LoadState node for reads

    uint16_t rate = compile_expr(ts, scope, ctx);
    if (rate == NODE_NONE) return NODE_NONE;

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::Integrator, 0, 0.0);
    if (slot == NODE_NONE) return NODE_NONE;

    // Build update graph: state_load + rate * dt_load
    uint16_t state_load = pool.make_state_load(slot);
    uint16_t dt_load = ctx.dt_node;
    uint16_t rate_dt = pool.make_binop(NodeOp::Mul, rate, dt_load);
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, rate_dt);

    // Store the update root
    pool.state_update_roots[slot] = updated;

    // Return state_load for reads (caller reads current state value)
    return state_load;
}

// ── UGen Helpers ───────────────────────────────────────────────────────────

// Shared "state slots exhausted" message, formatted once with the actual
// firmware/desktop cap (MAX_STATE_SLOTS differs between builds).
const char* state_slots_exhausted_msg() {
    static char buf[64];
    static bool initialized = false;
    if (!initialized) {
        snprintf(buf, sizeof(buf), "Too many state variables (max %u)",
                 (unsigned)MAX_STATE_SLOTS);
        initialized = true;
    }
    return buf;
}

// Unknown keyword on a stateful primitive — silently swallowing these hid
// typos and unsupported options (A9, values-types.md §2.3). :fresh is a
// spec'd-but-unimplemented identity option; reject it explicitly
// (state-identity.md §8.3).
uint16_t GraphBuilder::report_unknown_ugen_keyword(const Token& kw) {
    if (kw.symbol == sym.kw_fresh) {
        return report_error_cat(DiagnosticCategory::Type, kw,
            ":fresh is not implemented yet",
            "Remove :fresh, or use a distinct :id instead");
    }
    static char msg[96];
    const String& kw_str = getSymbolString(kw.symbol);
    snprintf(msg, sizeof(msg), "Unknown keyword %s for this form",
             kw_str.c_str());
    return report_error_cat(DiagnosticCategory::Type, kw, msg,
        "Check the keyword spelling — try :id (or :wave/:phase/:pw on oscillators)");
}

uint16_t GraphBuilder::alloc_state_slot(Sample init_value) {
    if (pool.state_slot_count >= MAX_STATE_SLOTS) {
        report_error_at(0, 0,
            state_slots_exhausted_msg(),
            "Remove unused integrate or defstate declarations");
        return NODE_NONE;
    }
    uint16_t slot = pool.state_slot_count++;
    pool.state_values[slot] = init_value;
    pool.state_observed[slot] = false;
    pool.state_owner_context[slot] = anon_state_context;
    return slot;
}

uint16_t GraphBuilder::resolve_or_alloc(StateID state_id, ResourceKind kind,
                                        uint8_t role, Sample init_value) {
    if (registry) {
        // Anonymous stateful expressions (no :id) get a structural/positional
        // key from the build context so recompiling the same program reuses
        // its slots instead of leaking one per compile (state-identity.md
        // §2.5). Without a context (scratch evals) fall through to the plain
        // allocator — scratch pools are reset per eval anyway.
        if (state_id == 0 && anon_state_context != ANON_STATE_CONTEXT_NONE) {
            state_id = make_anon_state_id(anon_state_context,
                                          anon_state_ordinal++);
        }
        if (state_id != 0) {
            StateResourceKey key{state_id, kind, role};
            uint16_t slot = registry->resolve(key, init_value,
                                              pool.state_values,
                                              pool.state_slot_count,
                                              anon_state_context);
            if (slot == NODE_NONE) {
                if (registry->last_owner_conflict) {
                    return report_error_at_cat(
                        DiagnosticCategory::Boundary, 0, 0,
                        "This state :id already has an update writer in another program",
                        "Declare one state source and share it through a pure named expression");
                }
                report_error_at(0, 0,
                    state_slots_exhausted_msg(),
                    "Remove unused stateful expressions");
                return slot;
            }
            // Duplicate active :id (state-identity.md §5.3/§8.1): two
            // stateful forms in the same compiled graph resolved to the same
            // resource — both would install update roots on one slot, which
            // is ambiguous. Reject instead of silently choosing one.
            if (slot < MAX_STATE_SLOTS && slot_claimed_this_build[slot]) {
                return report_error_at_cat(DiagnosticCategory::Boundary, 0, 0,
                    "This :id is already updated by another expression in the same program",
                    "Fork the :id, or use one state source (e.g. a shared phasor) with pure views");
            }
            if (slot < MAX_STATE_SLOTS) slot_claimed_this_build[slot] = true;
            if (slot < MAX_STATE_SLOTS) {
                if (registry->last_resolve_created)
                    pool.state_observed[slot] = false;
                pool.state_owner_context[slot] = anon_state_context;
            }
            return slot;
        }
    }
    return alloc_state_slot(init_value);
}

// ── UGen: phasor ───────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_phasor(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t freq = compile_expr(ts, scope, ctx);
    if (freq == NODE_NONE) return NODE_NONE;

    Sample init_phase = 0.0;
    StateID state_id = 0;
    SymbolID seen_keywords[2] = {};
    uint8_t seen_keyword_count = 0;

    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_phase) {
            uint16_t val = compile_expr(ts, scope, ctx);
            if (!is_const(val)) {
                return report_error_cat(DiagnosticCategory::Type, kw,
                    ":phase must be a constant number",
                    "Try: :phase 0.25");
            }
            init_phase = const_value(val);
        } else if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::OscillatorPhase, 0, init_phase);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t dt_load = ctx.dt_node;
    uint16_t freq_dt = pool.make_binop(NodeOp::Mul, freq, dt_load);
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, freq_dt);
    uint16_t wrapped = pool.make_unary(NodeOp::Frac, updated);

    pool.state_update_roots[slot] = wrapped;
    return state_load;
}

// ── UGen: lfo ──────────────────────────────────────────────────────────────

uint16_t GraphBuilder::build_osc_output(uint16_t state_load, uint16_t wave_type, uint16_t pw_node) {
    switch (wave_type) {
        case 0:  return pool.make_unary(NodeOp::USin, state_load);
        case 1:  return pool.make_unary(NodeOp::Tri, state_load);
        case 2:  return state_load; // saw = phasor [0,1)
        case 3:  return pool.make_binop(NodeOp::CmpLt, state_load, pw_node);
        case 4:  return pool.make_unary(NodeOp::UCos, state_load);
        default: return pool.make_unary(NodeOp::USin, state_load);
    }
}

uint16_t GraphBuilder::build_lfo(TokenStream& ts, Scope& scope, TimeContext& ctx, uint16_t default_wave) {
    uint16_t freq = compile_expr(ts, scope, ctx);
    if (freq == NODE_NONE) return NODE_NONE;

    uint16_t wave_type = default_wave;
    Sample init_phase = 0.0;
    uint16_t pulse_width_node = pool.make_const(0.5);
    StateID state_id = 0;
    SymbolID seen_keywords[4] = {};
    uint8_t seen_keyword_count = 0;

    auto& si = SymbolIntern::getInstance();

    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = si.getString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;

        ts.consume();

        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }

        if (kw.symbol == sym.kw_wave) {
            Token val = ts.consume();
            if (val.kind != TokenKind::Symbol) {
                return report_error_cat(DiagnosticCategory::Type, val,
                    ":wave must be a keyword like :sin, :cos, :tri, :saw, or :sqr",
                    "Try: (lfo 440 :wave :saw)");
            }
            if (val.symbol == sym.kw_sin)       wave_type = 0;
            else if (val.symbol == sym.kw_cos)  wave_type = 4;
            else if (val.symbol == sym.kw_tri)  wave_type = 1;
            else if (val.symbol == sym.kw_saw_kw) wave_type = 2;
            else if (val.symbol == sym.kw_sqr)  wave_type = 3;
            else {
                return report_error_cat(DiagnosticCategory::Type, val,
                    "Unknown waveform",
                    "Try :sin, :cos, :tri, :saw, or :sqr");
            }
        } else if (kw.symbol == sym.kw_phase) {
            uint16_t val = compile_expr(ts, scope, ctx);
            if (!is_const(val)) {
                return report_error_cat(DiagnosticCategory::Type, kw,
                    ":phase must be a constant number",
                    "Try: :phase 0.25");
            }
            init_phase = const_value(val);
        } else if (kw.symbol == sym.kw_pw) {
            pulse_width_node = compile_expr(ts, scope, ctx);
        } else if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::OscillatorPhase, 0, init_phase);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t dt_load = ctx.dt_node;
    uint16_t freq_dt = pool.make_binop(NodeOp::Mul, freq, dt_load);
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, freq_dt);
    uint16_t phase = pool.make_unary(NodeOp::Frac, updated);

    pool.state_update_roots[slot] = phase;

    return build_osc_output(state_load, wave_type, pulse_width_node);
}

uint16_t GraphBuilder::compile_lfo(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    return build_lfo(ts, scope, ctx, 0); // default: :sin
}

uint16_t GraphBuilder::compile_blfo(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    uint16_t result = build_lfo(ts, scope, ctx, 0);
    if (result == NODE_NONE) return NODE_NONE;
    return pool.make_unary(NodeOp::UniToBi, result);
}

uint16_t GraphBuilder::compile_lfo_sin(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    return build_lfo(ts, scope, ctx, 0);
}

uint16_t GraphBuilder::compile_lfo_tri(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    return build_lfo(ts, scope, ctx, 1);
}

uint16_t GraphBuilder::compile_lfo_saw(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    return build_lfo(ts, scope, ctx, 2);
}

uint16_t GraphBuilder::compile_lfo_sqr(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    return build_lfo(ts, scope, ctx, 3);
}

// ── UGen: slew ─────────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_slew(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (slew target rate [:id <id>])
    // Slew-rate limiter: moves toward target at max `rate` units/sec.
    // update: state + clamp(target - state, -rate*dt, rate*dt)

    uint16_t target = compile_expr(ts, scope, ctx);
    if (target == NODE_NONE) return NODE_NONE;
    uint16_t rate = compile_expr(ts, scope, ctx);
    if (rate == NODE_NONE) return NODE_NONE;

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::SlewAccumulator, 0, 0.0);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t dt_load = ctx.dt_node;

    // delta = target - state
    uint16_t delta = pool.make_binop(NodeOp::Sub, target, state_load);

    // step = rate * dt
    uint16_t step = pool.make_binop(NodeOp::Mul, rate, dt_load);

    // neg_step = -step
    uint16_t neg_step = pool.make_unary(NodeOp::Neg, step);

    // clamped_delta = clamp(-step, step, delta) — value-last convention
    uint16_t clamped = pool.make_ternary(NodeOp::Clamp, neg_step, step, delta);

    // new_state = state + clamped_delta
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, clamped);

    pool.state_update_roots[slot] = updated;
    return state_load;
}

// ── UGen: one-pole ─────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_one_pole(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (one-pole input cutoff [:id <id>])
    // First-order low-pass: alpha = min(1, 2*pi*cutoff*dt)
    // update: state + alpha * (input - state)

    uint16_t input = compile_expr(ts, scope, ctx);
    if (input == NODE_NONE) return NODE_NONE;
    uint16_t cutoff = compile_expr(ts, scope, ctx);
    if (cutoff == NODE_NONE) return NODE_NONE;

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::OnePole, 0, 0.0);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t dt_load = ctx.dt_node;

    // 2*pi*cutoff*dt
    uint16_t two_pi = pool.make_const(6.283185307179586);
    uint16_t cutoff_dt = pool.make_binop(NodeOp::Mul, cutoff, dt_load);
    uint16_t alpha_raw = pool.make_binop(NodeOp::Mul, two_pi, cutoff_dt);

    // alpha = min(1.0, alpha_raw)
    uint16_t one = pool.make_const(1.0);
    uint16_t alpha = pool.make_binop(NodeOp::Min, one, alpha_raw);

    // diff = input - state
    uint16_t diff = pool.make_binop(NodeOp::Sub, input, state_load);

    // scaled = alpha * diff
    uint16_t scaled = pool.make_binop(NodeOp::Mul, alpha, diff);

    // updated = state + scaled
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, scaled);

    pool.state_update_roots[slot] = updated;
    return state_load;
}

// ── UGen: env-follow ───────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_env_follow(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (env-follow input attack release [:id <id>])
    // Asymmetric envelope follower.
    // if |input| > state: state + attack * (|input| - state)
    // else:               state + release * (|input| - state)
    // attack/release are rate coefficients (higher = faster tracking).

    uint16_t input = compile_expr(ts, scope, ctx);
    if (input == NODE_NONE) return NODE_NONE;

    // Default attack/release if not provided
    uint16_t attack_node;
    uint16_t release_node;

    auto next_is_keyword = [&]() {
        if (ts.peek().kind != TokenKind::Symbol) return false;
        const String& name = getSymbolString(ts.peek().symbol);
        return name.length() > 0 && name.c_str()[0] == ':';
    };

    if (ts.peek().kind != TokenKind::RParen && !next_is_keyword()) {
        attack_node = compile_expr(ts, scope, ctx);
    } else {
        attack_node = pool.make_const(10.0);
    }
    if (ts.peek().kind != TokenKind::RParen && !next_is_keyword()) {
        release_node = compile_expr(ts, scope, ctx);
    } else {
        release_node = pool.make_const(5.0);
    }

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::EnvelopeFollower, 0, 0.0);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t dt_load = ctx.dt_node;

    // abs_input = abs(input)
    uint16_t abs_input = pool.make_unary(NodeOp::Abs, input);

    // diff = abs_input - state
    uint16_t diff = pool.make_binop(NodeOp::Sub, abs_input, state_load);

    // is_rising = diff > 0
    uint16_t zero = pool.make_const(0.0);
    uint16_t is_rising = pool.make_binop(NodeOp::CmpGt, diff, zero);

    // attack_coeff = min(1, attack * dt)
    uint16_t a_dt = pool.make_binop(NodeOp::Mul, attack_node, dt_load);
    uint16_t a_coeff = pool.make_binop(NodeOp::Min, pool.make_const(1.0), a_dt);

    // release_coeff = min(1, release * dt)
    uint16_t r_dt = pool.make_binop(NodeOp::Mul, release_node, dt_load);
    uint16_t r_coeff = pool.make_binop(NodeOp::Min, pool.make_const(1.0), r_dt);

    // coeff = is_rising ? attack_coeff : release_coeff
    uint16_t coeff = pool.make_select(is_rising, a_coeff, r_coeff);

    // updated = state + coeff * diff
    uint16_t scaled = pool.make_binop(NodeOp::Mul, coeff, diff);
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, scaled);

    pool.state_update_roots[slot] = updated;
    return state_load;
}

// ── UGen: sah (sample-and-hold) ────────────────────────────────────────────

uint16_t GraphBuilder::compile_sah(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (sah input trigger [:id <id>])
    // Aliases: latch
    // When trigger rises through 0.5, sample input. Otherwise hold previous.
    // update: (trigger > 0.5 && prev_trigger <= 0.5) ? input : state
    //
    // Rising-edge detection requires prev_trigger as a second state slot.

    uint16_t input = compile_expr(ts, scope, ctx);
    if (input == NODE_NONE) return NODE_NONE;
    uint16_t trigger = compile_expr(ts, scope, ctx);
    if (trigger == NODE_NONE) return NODE_NONE;

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    // Slot 0: held value
    uint16_t slot0 = resolve_or_alloc(state_id, ResourceKind::HeldValue, 0, 0.0);
    if (slot0 == NODE_NONE) return NODE_NONE;

    // Slot 1: previous trigger value
    uint16_t slot1 = resolve_or_alloc(state_id, ResourceKind::TriggerMemory, 0, 0.0);
    if (slot1 == NODE_NONE) return NODE_NONE;

    uint16_t held_load = pool.make_state_load(slot0);
    uint16_t prev_trig_load = pool.make_state_load(slot1);

    // rising = (trigger > 0.5) && (prev_trigger <= 0.5)
    uint16_t threshold = pool.make_const(0.5);
    uint16_t trig_hi = pool.make_binop(NodeOp::CmpGt, trigger, threshold);
    uint16_t prev_trig_lo = pool.make_binop(NodeOp::CmpLe, prev_trig_load, threshold);
    uint16_t rising = pool.make_binop(NodeOp::And, trig_hi, prev_trig_lo);

    // held = rising ? input : held
    uint16_t new_held = pool.make_select(rising, input, held_load);

    pool.state_update_roots[slot0] = new_held;
    pool.state_update_roots[slot1] = trigger; // store current trigger for next tick

    return held_load;
}

// ── UGen: noise ────────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_noise(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    (void)scope;
    (void)ctx;
    // (noise [:id <id>])
    // White noise source using deterministic hash of running counter.
    // Uses one state slot as a counter that increments each tick.
    // Output: HashIndex(counter) → [0,1]

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot = resolve_or_alloc(state_id, ResourceKind::NoiseCounter, 0, 0.0);
    if (slot == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot);
    uint16_t one = pool.make_const(1.0);

    // counter increments each tick
    uint16_t updated = pool.make_binop(NodeOp::Add, state_load, one);

    pool.state_update_roots[slot] = updated;

    // output = HashIndex(state) → [0,1]
    // Map to [-1, 1] for bipolar noise
    uint16_t hash_raw = pool.make_unary(NodeOp::HashIndex, state_load);
    return pool.make_unary(NodeOp::UniToBi, hash_raw);
}

// ── UGen: toggle ───────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_toggle(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (toggle trigger [:id <id>])
    // T-flip-flop: toggles 0↔1 on each rising edge of trigger.
    // Needs 2 state slots: toggle state + prev trigger.

    uint16_t trigger = compile_expr(ts, scope, ctx);
    if (trigger == NODE_NONE) return NODE_NONE;

    StateID state_id = 0;
    SymbolID seen_keywords[1] = {};
    uint8_t seen_keyword_count = 0;
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot0 = resolve_or_alloc(state_id, ResourceKind::ToggleState, 0, 0.0); // toggle state
    if (slot0 == NODE_NONE) return NODE_NONE;
    // role=1: toggle's trigger memory is a distinct resource from sah's
    // (role 0) and count's (role 2) — cross-primitive :id sharing must not
    // collide on the same TriggerMemory slot (A8, state-identity.md §3.2/§3.5).
    uint16_t slot1 = resolve_or_alloc(state_id, ResourceKind::TriggerMemory, 1, 0.0); // prev trigger
    if (slot1 == NODE_NONE) return NODE_NONE;

    uint16_t state_load = pool.make_state_load(slot0);
    uint16_t prev_trig_load = pool.make_state_load(slot1);

    uint16_t threshold = pool.make_const(0.5);
    uint16_t trig_hi = pool.make_binop(NodeOp::CmpGt, trigger, threshold);
    uint16_t prev_trig_lo = pool.make_binop(NodeOp::CmpLe, prev_trig_load, threshold);
    uint16_t rising = pool.make_binop(NodeOp::And, trig_hi, prev_trig_lo);

    // If rising: flip (1 - state). Otherwise: keep state.
    uint16_t one = pool.make_const(1.0);
    uint16_t flipped = pool.make_binop(NodeOp::Sub, one, state_load);
    uint16_t new_state = pool.make_select(rising, flipped, state_load);

    pool.state_update_roots[slot0] = new_state;
    pool.state_update_roots[slot1] = trigger;

    return state_load;
}

// ── UGen: count ────────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_count(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (count trigger [:reset reset-trigger] [:id <id>])
    // Counts rising edges of trigger. Resets to 0 on rising edge of reset.
    // Needs 3 state slots: counter, prev trigger, prev reset.

    uint16_t trigger = compile_expr(ts, scope, ctx);
    if (trigger == NODE_NONE) return NODE_NONE;

    // Optional reset argument
    uint16_t reset_trigger = pool.make_const(0.0);
    StateID state_id = 0;
    SymbolID seen_keywords[2] = {};
    uint8_t seen_keyword_count = 0;

    // Parse keywords for :reset and :id
    while (ts.peek().kind == TokenKind::Symbol) {
        Token kw = ts.peek();
        const String& kw_str = getSymbolString(kw.symbol);
        if (kw_str.length() == 0 || kw_str.c_str()[0] != ':') break;
        ts.consume();
        if (!remember_keyword_once(kw.symbol, seen_keywords, seen_keyword_count)) {
            return report_error_cat(DiagnosticCategory::Arity, kw,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
        }
        if (kw.symbol == sym.kw_reset) {
            reset_trigger = compile_expr(ts, scope, ctx);
        } else if (kw.symbol == sym.kw_id) {
            Token id_tok = ts.consume();
            if (id_tok.kind == TokenKind::String && source_base) {
                state_id = internSymbol(source_base + id_tok.string.offset, id_tok.string.length);
            } else if (id_tok.kind == TokenKind::Symbol) {
                state_id = id_tok.symbol;
            } else {
                return report_error_cat(DiagnosticCategory::Type, id_tok,
                    ":id must be a string or keyword",
                    "Try: (phasor 1 :id \"my-phase\")");
            }
        } else {
            return report_unknown_ugen_keyword(kw);
        }
    }

    uint16_t slot0 = resolve_or_alloc(state_id, ResourceKind::Counter, 0, 0.0); // counter
    if (slot0 == NODE_NONE) return NODE_NONE;
    // role=2: distinct from sah (0) and toggle (1) — see A8 note in
    // compile_toggle.
    uint16_t slot1 = resolve_or_alloc(state_id, ResourceKind::TriggerMemory, 2, 0.0); // prev trigger
    if (slot1 == NODE_NONE) return NODE_NONE;
    uint16_t slot2 = resolve_or_alloc(state_id, ResourceKind::ResetLatch, 0, 0.0); // prev reset
    if (slot2 == NODE_NONE) return NODE_NONE;

    uint16_t counter_load = pool.make_state_load(slot0);
    uint16_t prev_trig_load = pool.make_state_load(slot1);
    uint16_t prev_reset_load = pool.make_state_load(slot2);

    uint16_t threshold = pool.make_const(0.5);
    uint16_t one = pool.make_const(1.0);

    // Detect trigger rising edge
    uint16_t trig_hi = pool.make_binop(NodeOp::CmpGt, trigger, threshold);
    uint16_t prev_trig_lo = pool.make_binop(NodeOp::CmpLe, prev_trig_load, threshold);
    uint16_t trig_rising = pool.make_binop(NodeOp::And, trig_hi, prev_trig_lo);

    // Detect reset rising edge
    uint16_t reset_hi = pool.make_binop(NodeOp::CmpGt, reset_trigger, threshold);
    uint16_t prev_reset_lo = pool.make_binop(NodeOp::CmpLe, prev_reset_load, threshold);
    uint16_t reset_rising = pool.make_binop(NodeOp::And, reset_hi, prev_reset_lo);

    // new_counter = reset_rising ? 0 : (trig_rising ? counter + 1 : counter)
    uint16_t incremented = pool.make_binop(NodeOp::Add, counter_load, one);
    uint16_t after_trig = pool.make_select(trig_rising, incremented, counter_load);
    uint16_t new_counter = pool.make_select(reset_rising, pool.make_const(0.0), after_trig);

    pool.state_update_roots[slot0] = new_counter;
    pool.state_update_roots[slot1] = trigger;
    pool.state_update_roots[slot2] = reset_trigger;

    return counter_load;
}

// -- Live-edit ---------------------------------------------------------------

namespace {

struct LiveEditSpec {
    uint16_t form_start = 0;
    NodePool::SlotVariant variant = NodePool::SlotVariant::Numeric;
    Sample seed = 0.0;
    char seed_keyword[MAX_LIVE_SLOT_OPTION_LEN] = {};

    char id[MAX_LIVE_SLOT_ID] = {};
    bool has_id = false;
    bool has_min = false;
    bool has_max = false;
    bool has_options = false;
    Sample min_value = 0.0;
    Sample max_value = 1.0;
    Sample step = 0.0;
    int precision = -1;
    char options[MAX_LIVE_SLOT_OPTIONS][MAX_LIVE_SLOT_OPTION_LEN] = {};
    uint8_t option_count = 0;
};

template <size_t Capacity>
void copy_bounded(char (&destination)[Capacity], const char* source) {
    const size_t length = strnlen(source, Capacity - 1);
    std::memcpy(destination, source, length);
    destination[length] = '\0';
}

bool parse_live_edit_seed(GraphBuilder& builder, TokenStream& ts,
                          LiveEditSpec& spec) {
    const Token seed_token = ts.peek();
    if (seed_token.kind == TokenKind::LParen) {
        const uint16_t saved_position = ts.pos;
        ts.consume();
        const Token inner_head = ts.peek();
        ts.rewind(saved_position);
        if (inner_head.kind == TokenKind::Symbol &&
            inner_head.symbol == GraphBuilder::sym.live_edit) {
            builder.report_error_at_cat(
                DiagnosticCategory::Type, seed_token.span_start,
                seed_token.span_len,
                "Can't use a nested live-edit as the seed of another live-edit",
                "Each live-edit wraps a single literal value");
        } else {
            builder.report_error_at_cat(
                DiagnosticCategory::Type, seed_token.span_start,
                seed_token.span_len,
                "live-edit seed must be a literal, not an expression",
                "Try: (live-edit 0.5 :id \"x\" :min 0 :max 1)");
        }
        return false;
    }

    if (seed_token.kind == TokenKind::Number) {
        if (!std::isfinite(seed_token.number)) {
            builder.report_error_at_cat(
                DiagnosticCategory::Type, seed_token.span_start,
                seed_token.span_len,
                "live-edit numeric seed must be finite",
                "Use a finite numeric literal");
            return false;
        }
        spec.seed = seed_token.number;
    } else if (seed_token.kind == TokenKind::Symbol) {
        const String& name = getSymbolString(seed_token.symbol);
        if (name == "true" || name == "false") {
            spec.variant = NodePool::SlotVariant::Boolean;
            spec.seed = name == "true" ? 1.0 : 0.0;
        } else if (name.length() > 1 && name.c_str()[0] == ':') {
            if (name.length() >= MAX_LIVE_SLOT_OPTION_LEN) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Overflow, seed_token.span_start,
                    seed_token.span_len,
                    "live-edit keyword seed is too long",
                    "Use a keyword shorter than 32 bytes");
                return false;
            }
            spec.variant = NodePool::SlotVariant::Keyword;
            std::memcpy(spec.seed_keyword, name.c_str(), name.length());
            spec.seed_keyword[name.length()] = '\0';
        } else {
            builder.report_error_at_cat(
                DiagnosticCategory::Type, seed_token.span_start,
                seed_token.span_len,
                "live-edit seed must be a number, boolean, or keyword literal",
                "Try 0.5, true, false, or :up");
            return false;
        }
    } else {
        builder.report_error_at_cat(
            DiagnosticCategory::Type, seed_token.span_start,
            seed_token.span_len,
            "live-edit seed must be a number, boolean, or keyword literal",
            "Try: (live-edit 0.5 :id \"x\" :min 0 :max 1)");
        return false;
    }

    ts.consume();
    return true;
}

bool parse_live_edit_option_vector(GraphBuilder& builder, TokenStream& ts,
                                   LiveEditSpec& spec, const Token& open) {
    while (!ts.at_end() && ts.peek().kind != TokenKind::RBracket) {
        const Token option = ts.consume();
        if (option.kind != TokenKind::Symbol) {
            builder.report_error_at_cat(
                DiagnosticCategory::Type, option.span_start, option.span_len,
                ":options entries must be keywords",
                "Try: :options [:up :down]");
            return false;
        }
        const String& option_name = getSymbolString(option.symbol);
        if (option_name.length() <= 1 || option_name.c_str()[0] != ':') {
            builder.report_error_at_cat(
                DiagnosticCategory::Type, option.span_start, option.span_len,
                ":options entries must be keywords",
                "Try: :options [:up :down]");
            return false;
        }
        if (option_name.length() >= MAX_LIVE_SLOT_OPTION_LEN) {
            builder.report_error_at_cat(
                DiagnosticCategory::Overflow, option.span_start,
                option.span_len, "A live-edit option is too long",
                "Use keywords shorter than 32 bytes");
            return false;
        }
        if (spec.option_count >= MAX_LIVE_SLOT_OPTIONS) {
            builder.report_error_at_cat(
                DiagnosticCategory::Overflow, option.span_start,
                option.span_len, "Too many live-edit options",
                MAX_LIVE_SLOT_OPTIONS == 8
                    ? "Use at most 8 options on firmware"
                    : "Use at most 16 options");
            return false;
        }
        for (uint8_t i = 0; i < spec.option_count; ++i) {
            if (std::strncmp(spec.options[i], option_name.c_str(),
                             MAX_LIVE_SLOT_OPTION_LEN) == 0) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Arity, option.span_start,
                    option.span_len,
                    "A live-edit option may appear only once",
                    "Remove the duplicate option");
                return false;
            }
        }
        std::memcpy(spec.options[spec.option_count], option_name.c_str(),
                    option_name.length());
        spec.options[spec.option_count][option_name.length()] = '\0';
        ++spec.option_count;
    }

    if (ts.peek().kind != TokenKind::RBracket) {
        builder.report_error_at_cat(
            DiagnosticCategory::Syntax, open.span_start, open.span_len,
            "Unclosed live-edit :options vector", "Add the closing ]");
        return false;
    }
    ts.consume();
    if (spec.option_count == 0) {
        builder.report_error_at_cat(
            DiagnosticCategory::Arity, open.span_start, open.span_len,
            "live-edit :options cannot be empty",
            "Include at least the seed keyword");
        return false;
    }
    spec.has_options = true;
    return true;
}

bool parse_live_edit_keywords(GraphBuilder& builder, TokenStream& ts,
                              LiveEditSpec& spec) {
    SymbolID seen_keywords[7] = {};
    uint8_t seen_keyword_count = 0;
    auto& symbols = SymbolIntern::getInstance();

    while (ts.peek().kind == TokenKind::Symbol) {
        const Token keyword_token = ts.peek();
        const String& keyword = symbols.getString(keyword_token.symbol);
        if (keyword.length() == 0 || keyword.c_str()[0] != ':') break;
        ts.consume();

        if (!remember_keyword_once(keyword_token.symbol, seen_keywords,
                                   seen_keyword_count)) {
            builder.report_error_cat(
                DiagnosticCategory::Arity, keyword_token,
                "A keyword may appear only once in a form",
                "Remove the duplicate keyword and keep one value");
            return false;
        }

        if (keyword == ":id") {
            const Token value = ts.consume();
            if (value.kind != TokenKind::String) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Type, value.span_start, value.span_len,
                    ":id must be a string", "Try: :id \"myknob\"");
                return false;
            }
            if (!builder.source_base) {
                builder.report_error_at(
                    value.span_start, value.span_len,
                    "Internal: source text unavailable for string resolution");
                return false;
            }
            uint16_t length = value.string.length;
            if (length >= MAX_LIVE_SLOT_ID) length = MAX_LIVE_SLOT_ID - 1;
            std::memcpy(spec.id, builder.source_base + value.string.offset,
                        length);
            spec.id[length] = '\0';
            spec.has_id = true;
        } else if (keyword == ":min" || keyword == ":max") {
            const Token value = ts.consume();
            if (value.kind != TokenKind::Number ||
                !std::isfinite(value.number)) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Type, value.span_start, value.span_len,
                    keyword == ":min" ? ":min must be a finite number"
                                      : ":max must be a finite number",
                    keyword == ":min" ? "Try: :min 0" : "Try: :max 1");
                return false;
            }
            if (keyword == ":min") {
                spec.min_value = value.number;
                spec.has_min = true;
            } else {
                spec.max_value = value.number;
                spec.has_max = true;
            }
        } else if (keyword == ":name") {
            const Token value = ts.consume();
            if (value.kind != TokenKind::String) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Type, value.span_start, value.span_len,
                    ":name must be a string", "Try: :name \"cutoff\"");
                return false;
            }
            // The editor consumes the display name from source. It has no
            // effect on compiler/runtime slot identity.
        } else if (keyword == ":step") {
            const Token value = ts.consume();
            if (value.kind != TokenKind::Number ||
                !std::isfinite(value.number) || value.number <= 0.0) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Type, value.span_start, value.span_len,
                    ":step must be a positive finite number",
                    "Try: :step 0.01");
                return false;
            }
            spec.step = value.number;
        } else if (keyword == ":precision") {
            const Token value = ts.consume();
            if (value.kind != TokenKind::Number ||
                !std::isfinite(value.number) || value.number < 0.0 ||
                std::floor(value.number) != value.number ||
                value.number > 2147483647.0) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Type, value.span_start, value.span_len,
                    ":precision must be a non-negative whole number",
                    "Try: :precision 2");
                return false;
            }
            spec.precision = static_cast<int>(value.number);
        } else if (keyword == ":options") {
            const Token open = ts.consume();
            if (open.kind != TokenKind::LBracket) {
                builder.report_error_at_cat(
                    DiagnosticCategory::Type, open.span_start, open.span_len,
                    ":options must be a vector of keywords",
                    "Try: :options [:up :down]");
                return false;
            }
            if (!parse_live_edit_option_vector(builder, ts, spec, open)) {
                return false;
            }
        } else {
            builder.report_unknown_ugen_keyword(keyword_token);
            return false;
        }
    }
    return true;
}

bool validate_live_edit_spec(GraphBuilder& builder, LiveEditSpec& spec) {
    if (!spec.has_id) {
        builder.report_error_at_cat(
            DiagnosticCategory::Arity, spec.form_start, 1,
            "live-edit requires :id",
            "Try: (live-edit 0.5 :id \"x\" :min 0 :max 1)");
        return false;
    }
    if (spec.variant == NodePool::SlotVariant::Numeric && !spec.has_min) {
        builder.report_error_at_cat(
            DiagnosticCategory::Arity, spec.form_start, 1,
            "live-edit requires :min",
            "Try: (live-edit 0.5 :id \"x\" :min 0 :max 1)");
        return false;
    }
    if (spec.variant == NodePool::SlotVariant::Numeric && !spec.has_max) {
        builder.report_error_at_cat(
            DiagnosticCategory::Arity, spec.form_start, 1,
            "live-edit requires :max",
            "Try: (live-edit 0.5 :id \"x\" :min 0 :max 1)");
        return false;
    }
    if (spec.variant == NodePool::SlotVariant::Numeric &&
        spec.min_value >= spec.max_value) {
        builder.report_error_at_cat(
            DiagnosticCategory::Overflow, spec.form_start, 1,
            "live-edit :min must be less than :max",
            "Swap :min and :max values");
        return false;
    }
    if (spec.variant != NodePool::SlotVariant::Keyword && spec.has_options) {
        builder.report_error_at_cat(
            DiagnosticCategory::Type, spec.form_start, 1,
            "live-edit :options is valid only for a keyword seed",
            "Remove :options or use a keyword seed such as :up");
        return false;
    }
    if (spec.variant != NodePool::SlotVariant::Keyword) return true;

    if (!spec.has_options) {
        copy_bounded(spec.options[0], spec.seed_keyword);
        spec.option_count = 1;
        builder.report_warning(
            spec.form_start, 1,
            "Keyword live-edit omitted :options; using the seed only",
            "Add :options with every allowed keyword");
    }
    for (uint8_t i = 0; i < spec.option_count; ++i) {
        if (std::strncmp(spec.options[i], spec.seed_keyword,
                         MAX_LIVE_SLOT_OPTION_LEN) == 0) {
            spec.seed = static_cast<Sample>(i);
            return true;
        }
    }
    builder.report_error_at_cat(
        DiagnosticCategory::Type, spec.form_start, 1,
        "live-edit keyword seed must appear in :options",
        "Add the seed keyword to the options vector");
    return false;
}

bool live_edit_id_seen(const GraphBuilder& builder, const char* id) {
    for (uint16_t i = 0; i < builder.live_edit_ids_count; ++i) {
        if (std::strncmp(builder.live_edit_ids_seen[i], id,
                         MAX_LIVE_SLOT_ID) == 0) {
            return true;
        }
    }
    return false;
}

void record_live_edit_id(GraphBuilder& builder, const char* id) {
    if (builder.live_edit_ids_count < GraphBuilder::MAX_IDS_PER_BUILD) {
        copy_bounded(
            builder.live_edit_ids_seen[builder.live_edit_ids_count], id);
        ++builder.live_edit_ids_count;
    }
    if (builder.shared_live_edit_ids && builder.inline_depth == 0) {
        builder.shared_live_edit_ids->add(id);
    }
}

void copy_live_edit_options(NodePool::LiveSlot& slot,
                            const LiveEditSpec& spec) {
    slot.options_count = spec.option_count;
    std::memset(slot.options, 0, sizeof(slot.options));
    for (uint8_t i = 0; i < spec.option_count; ++i) {
        copy_bounded(slot.options[i], spec.options[i]);
    }
}

uint16_t update_existing_live_edit(GraphBuilder& builder, int16_t slot_index,
                                   const LiveEditSpec& spec) {
    builder.remember_live_slot(static_cast<uint16_t>(slot_index));
    NodePool::LiveSlot& old_slot = builder.pool.live_slots[slot_index];
    const NodePool::SlotVariant old_variant = old_slot.variant;
    const Sample preserved_value = old_slot.value;
    char preserved_keyword[MAX_LIVE_SLOT_OPTION_LEN] = {};
    if (old_variant == NodePool::SlotVariant::Keyword) {
        const int old_index = static_cast<int>(old_slot.value);
        if (old_index >= 0 && old_index < old_slot.options_count) {
            copy_bounded(preserved_keyword, old_slot.options[old_index]);
        }
    }

    builder.pool.alloc_live_slot(
        spec.id, spec.seed, spec.min_value, spec.max_value, spec.variant,
        spec.step, spec.precision, builder.anon_state_context);
    NodePool::LiveSlot& slot = builder.pool.live_slots[slot_index];
    copy_live_edit_options(slot, spec);

    if (old_variant != spec.variant) {
        slot.value = spec.seed;
    } else if (spec.variant == NodePool::SlotVariant::Keyword) {
        slot.value = spec.seed;
        for (uint8_t i = 0; i < spec.option_count; ++i) {
            if (std::strncmp(spec.options[i], preserved_keyword,
                             MAX_LIVE_SLOT_OPTION_LEN) == 0) {
                slot.value = static_cast<Sample>(i);
                break;
            }
        }
    } else if (spec.variant == NodePool::SlotVariant::Numeric) {
        slot.value = std::max(spec.min_value,
                              std::min(preserved_value, spec.max_value));
    } else {
        slot.value = preserved_value != 0.0 ? 1.0 : 0.0;
    }
    return builder.pool.make_slot_load(static_cast<uint16_t>(slot_index));
}

uint16_t bind_live_edit(GraphBuilder& builder, const LiveEditSpec& spec) {
    if (builder.shared_live_edit_ids && builder.inline_depth == 0 &&
        builder.shared_live_edit_ids->contains(spec.id)) {
        return builder.report_error_at_cat(
            DiagnosticCategory::Boundary, spec.form_start, 1,
            "duplicate live-edit :id in this document",
            "Each live-edit must have a unique :id across all outputs");
    }

    const int16_t existing_slot = builder.pool.find_live_slot(spec.id);
    if (existing_slot >= 0) {
        if (builder.pool.live_slots[existing_slot].owner_context !=
            builder.anon_state_context) {
            return builder.report_error_at_cat(
                DiagnosticCategory::Boundary, spec.form_start, 1,
                "duplicate live-edit :id is owned by another signal",
                "Each output or state declaration must use distinct live-edit IDs");
        }
        const bool seen_this_build = live_edit_id_seen(builder, spec.id);
        if (seen_this_build && builder.inline_depth == 0) {
            return builder.report_error_at_cat(
                DiagnosticCategory::Boundary, spec.form_start, 1,
                "duplicate live-edit :id in this document",
                "Each live-edit must have a unique :id");
        }
        if (!seen_this_build) record_live_edit_id(builder, spec.id);
        return update_existing_live_edit(builder, existing_slot, spec);
    }

    record_live_edit_id(builder, spec.id);
    const int16_t slot_index = builder.pool.alloc_live_slot(
        spec.id, spec.seed, spec.min_value, spec.max_value, spec.variant,
        spec.step, spec.precision, builder.anon_state_context);
    if (slot_index < 0) {
        return builder.report_error_at_cat(
            DiagnosticCategory::Overflow, spec.form_start, 1,
            MAX_LIVE_SLOTS == 256
                ? "too many live-edit slots (max 256)"
                : "too many live-edit slots (max 32)",
            "Remove unused live-edit declarations");
    }
    copy_live_edit_options(builder.pool.live_slots[slot_index], spec);
    return builder.pool.make_slot_load(static_cast<uint16_t>(slot_index));
}

} // namespace

uint16_t GraphBuilder::compile_live_edit(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (live-edit <literal> :id <string> [:min <num> :max <num>]
    //            [:name <str>] [:options [<keyword> ...]]
    //            [:step <num>] [:precision <non-negative-int>])
    (void)scope;
    (void)ctx;
    LiveEditSpec spec;
    spec.form_start = ts.peek().span_start > 0 ? ts.peek().span_start - 1 : 0;

    // 0. Reject if in a context that forbids live-edit (defstate :initial, quote)
    if (reject_live_edit) {
        return report_error_at_cat(DiagnosticCategory::Boundary, spec.form_start, 1,
            "live-edit is not valid here",
            "live-edit cannot appear inside defstate initial values or quoted forms");
    }
    if (!parse_live_edit_seed(*this, ts, spec) ||
        !parse_live_edit_keywords(*this, ts, spec) ||
        !validate_live_edit_spec(*this, spec)) {
        return NODE_NONE;
    }
    return bind_live_edit(*this, spec);
}

// -- Random / Hash -----------------------------------------------------------

uint16_t GraphBuilder::compile_random(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (random)       -> HashIndex(beat_num) -> [0,1]
    // (random lo hi) -> lo + HashIndex(beat_num) * (hi - lo)
    if (ts.peek().kind == TokenKind::RParen) {
        // No args: hash of beat_num
        uint16_t beat_num = expand_beat_num(ctx);
        return pool.make_unary(NodeOp::HashIndex, beat_num);
    }

    uint16_t lo = compile_expr(ts, scope, ctx);
    if (ts.peek().kind == TokenKind::RParen) {
        // One arg: treat as (random 0 lo)
        uint16_t beat_num = expand_beat_num(ctx);
        uint16_t raw = pool.make_unary(NodeOp::HashIndex, beat_num);
        return pool.make_binop(NodeOp::Mul, raw, lo);
    }

    uint16_t hi = compile_expr(ts, scope, ctx);
    // Two args: lo + hash * (hi - lo)
    uint16_t beat_num = expand_beat_num(ctx);
    uint16_t raw = pool.make_unary(NodeOp::HashIndex, beat_num);
    uint16_t range_node = pool.make_binop(NodeOp::Sub, hi, lo);
    uint16_t scaled = pool.make_binop(NodeOp::Mul, raw, range_node);
    return pool.make_binop(NodeOp::Add, lo, scaled);
}

uint16_t GraphBuilder::compile_index_rand(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (index-rand idx)       -> HashIndex(idx) -> [0,1]
    // (index-rand idx lo hi) -> lo + HashIndex(idx) * (hi - lo)
    uint16_t idx = compile_expr(ts, scope, ctx);

    if (ts.peek().kind == TokenKind::RParen) {
        // One arg: hash of idx
        return pool.make_unary(NodeOp::HashIndex, idx);
    }

    uint16_t lo = compile_expr(ts, scope, ctx);
    if (ts.peek().kind == TokenKind::RParen) {
        // Two args: treat as (index-rand idx 0 lo) -- hash * lo
        uint16_t raw = pool.make_unary(NodeOp::HashIndex, idx);
        return pool.make_binop(NodeOp::Mul, raw, lo);
    }

    uint16_t hi = compile_expr(ts, scope, ctx);
    // Three args: lo + hash * (hi - lo)
    uint16_t raw = pool.make_unary(NodeOp::HashIndex, idx);
    uint16_t range_node = pool.make_binop(NodeOp::Sub, hi, lo);
    uint16_t scaled = pool.make_binop(NodeOp::Mul, raw, range_node);
    return pool.make_binop(NodeOp::Add, lo, scaled);
}

uint16_t GraphBuilder::compile_range(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    // (range end) or (range start end) or (range start end step)
    // All arguments must fold to constants.
    uint16_t arg1 = compile_expr(ts, scope, ctx);

    Sample start = 0, end_val, step_val = 1;

    if (ts.peek().kind == TokenKind::RParen) {
        if (!is_const(arg1)) {
            return report_error_at_cat(DiagnosticCategory::Type, 0, 0,
                "range needs values known at compile time",
                "Try: (range 1 8) or use a literal vector [1 2 3 4 5 6 7]");
        }
        end_val = const_value(arg1);
    } else {
        uint16_t arg2 = compile_expr(ts, scope, ctx);
        if (ts.peek().kind == TokenKind::RParen) {
            if (!is_const(arg1) || !is_const(arg2)) {
                return report_error_at_cat(DiagnosticCategory::Type, 0, 0,
                    "range needs values known at compile time",
                    "Try: (range 1 8) or use a literal vector");
            }
            start = const_value(arg1);
            end_val = const_value(arg2);
        } else {
            uint16_t arg3 = compile_expr(ts, scope, ctx);
            if (!is_const(arg1) || !is_const(arg2) || !is_const(arg3)) {
                return report_error_at_cat(DiagnosticCategory::Type, 0, 0,
                    "range needs values known at compile time",
                    "Try: (range 1 8) or use a literal vector");
            }
            start = const_value(arg1);
            end_val = const_value(arg2);
            step_val = const_value(arg3);
        }
    }

    // This is used as a collection producer (e.g., for `for` loops)
    // We return the last element as the scalar value
    // The collection is built in resolve_collection which calls compile_range
    Sample v = start;
    uint16_t last = pool.make_const(0.0);
    for (int i = 0; i < 64 && (step_val > 0 ? v < end_val : v > end_val); i++) {
        last = pool.make_const(v);
        v += step_val;
    }
    return last;
}

// ── Vector Literal ──────────────────────────────────────────────────────────

uint16_t GraphBuilder::compile_vector_literal(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    ts.consume(); // eat '['

    // Collect elements as doubles (for data table)
    Sample values[64];
    uint16_t count = 0;

    while (ts.peek().kind != TokenKind::RBracket && !ts.at_end() && count < 64) {
        Token elem_tok = ts.peek();
        uint16_t elem = compile_expr(ts, scope, ctx);
        if (is_const(elem)) {
            values[count++] = const_value(elem);
        } else {
            // A vector literal lowers to a static Sample table; a time-varying
            // per-slot signal can't be represented. Fail loudly rather than
            // silently substituting 0 (values-types.md §1.7). For time-varying
            // values iterate with (for x [...] ...).
            return report_error_at_cat(DiagnosticCategory::Type,
                elem_tok.span_start, elem_tok.span_len,
                "Vector elements here must be constant numbers",
                "Use constants, or iterate with (for x [...] ...) for time-varying values");
        }
    }
    if (count == 64 && ts.peek().kind != TokenKind::RBracket && !ts.at_end()) {
        Token excess = ts.peek();
        report_oversized_vector(ts, excess);
        return NODE_NONE;
    }
    ts.expect(TokenKind::RBracket);

    // Store as data table and return the length as a constant
    cells.store_data_table(values, count);
    return pool.make_const((Sample)count);
}

// ── Collection Resolution ───────────────────────────────────────────────────

GraphBuilder::Collection GraphBuilder::resolve_collection(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    switch (ts.peek().kind) {
        case TokenKind::LBracket:
            return resolve_literal_collection(ts, scope, ctx);
        case TokenKind::Symbol:
            return resolve_symbol_collection(ts);
        case TokenKind::LParen:
            return resolve_range_collection(ts, scope, ctx);
        default:
            return Collection{};
    }
}

GraphBuilder::Collection GraphBuilder::resolve_literal_collection(
        TokenStream& ts, Scope& scope, TimeContext& ctx) {
    Collection collection;
    ts.consume();
    while (ts.peek().kind != TokenKind::RBracket && !ts.at_end() &&
           collection.count < 64) {
        collection.element_nodes[collection.count++] =
            compile_expr(ts, scope, ctx);
    }
    if (collection.count == 64 && ts.peek().kind != TokenKind::RBracket &&
        !ts.at_end()) {
        report_oversized_vector(ts, ts.peek());
        return collection;
    }
    ts.expect(TokenKind::RBracket);
    collection.ok = true;
    return collection;
}

GraphBuilder::Collection GraphBuilder::resolve_symbol_collection(
        TokenStream& ts) {
    Collection collection;
    const SymbolID symbol = ts.consume().symbol;
    if (symbol >= MAX_CELLS) return collection;

    const Cell& cell = cells.cells[symbol];
    if (cell.kind != CellKind::Data) return collection;
    add_dependency(symbol);
    uint16_t length = 0;
    const Sample* data = cells.get_data_table(cell.data_table_id, length);
    if (!data) return collection;

    for (uint16_t i = 0; i < length && collection.count < 64; ++i) {
        collection.element_nodes[collection.count++] = pool.make_const(data[i]);
    }
    collection.ok = true;
    return collection;
}

void GraphBuilder::fill_range_collection(Collection& collection, Sample start,
                                         Sample end, Sample step) {
    for (Sample value = start;
         collection.count < 64 && (step > 0 ? value < end : value > end);
         value += step) {
        collection.element_nodes[collection.count++] = pool.make_const(value);
    }
    collection.ok = true;
}

GraphBuilder::Collection GraphBuilder::resolve_range_collection(
        TokenStream& ts, Scope& scope, TimeContext& ctx) {
    Collection collection;
    const uint16_t form_start = ts.pos;
    auto reject_form = [&]() {
        ts.rewind(form_start);
        skip_form(ts);
        return collection;
    };
    ts.consume();
    const Token function = ts.peek();
    if (function.kind != TokenKind::Symbol || function.symbol != sym.range) {
        return reject_form();
    }

    ts.consume();
    const uint16_t first = compile_expr(ts, scope, ctx);
    if (ts.peek().kind == TokenKind::RParen) {
        if (is_const(first)) {
            ts.consume();
            fill_range_collection(collection, 0.0, const_value(first), 1.0);
            return collection;
        }
        return reject_form();
    }

    const uint16_t second = compile_expr(ts, scope, ctx);
    if (ts.peek().kind == TokenKind::RParen) {
        if (is_const(first) && is_const(second)) {
            ts.consume();
            fill_range_collection(collection, const_value(first),
                                  const_value(second), 1.0);
            return collection;
        }
        return reject_form();
    }

    const uint16_t third = compile_expr(ts, scope, ctx);
    if (ts.peek().kind == TokenKind::RParen && is_const(first) &&
        is_const(second) && is_const(third)) {
        ts.consume();
        fill_range_collection(collection, const_value(first),
                              const_value(second), const_value(third));
        return collection;
    }
    return reject_form();
}

// ── Data Table Resolution ───────────────────────────────────────────────────

GraphBuilder::DataRef GraphBuilder::resolve_data_table(TokenStream& ts, Scope& scope, TimeContext& ctx) {
    DataRef ref = { 0, 0, false };

    Token tok = ts.peek();

    // Literal vector [1 2 3]
    if (tok.kind == TokenKind::LBracket) {
        ts.consume(); // eat '['
        Sample values[64];
        uint16_t count = 0;
        while (ts.peek().kind != TokenKind::RBracket && !ts.at_end() && count < 64) {
            Token elem_tok = ts.peek();
            uint16_t elem = compile_expr(ts, scope, ctx);
            if (is_const(elem)) {
                values[count++] = const_value(elem);
            } else {
                // Data-consuming primitives (step/seq/gates/interp/…) lower a
                // vector to a static Sample table read by index, so a per-slot
                // time-varying signal can't be represented here. Fail loudly
                // rather than silently substituting 0 (values-types.md §1.7).
                report_error_at_cat(DiagnosticCategory::Type,
                    elem_tok.span_start, elem_tok.span_len,
                    "Vector elements here must be constant numbers",
                    "Use constants, or iterate with (for x [...] ...) for time-varying values");
                return ref; // ref.ok == false
            }
        }
        if (count == 64 && ts.peek().kind != TokenKind::RBracket &&
            !ts.at_end()) {
            Token excess = ts.peek();
            report_oversized_vector(ts, excess);
            return ref;
        }
        ts.expect(TokenKind::RBracket);

        // Store in data pool
        uint16_t table_id = cells.store_data_table(values, count);
        if (table_id != UINT8_MAX) {
            ref.table_id = table_id;
            ref.length = count;
            ref.ok = true;
        } else {
            // Table pool exhausted — surface it instead of failing silently
            // (callers would otherwise report a misleading arity error).
            report_error_at_cat(DiagnosticCategory::Overflow,
                tok.span_start, tok.span_len,
                "Out of data table storage for this vector",
                "Remove unused vectors or reuse a defined vector name");
        }
        return ref;
    }

    // Symbol reference
    if (tok.kind == TokenKind::Symbol) {
        ts.consume();
        SymbolID sym_id = tok.symbol;
        if (sym_id < MAX_CELLS) {
            const Cell& cell = cells.cells[sym_id];
            if (cell.kind == CellKind::Data) {
                add_dependency(sym_id);
                if (cell.data_table_id >= cells.data_table_count) {
                    report_error_at_cat(
                        DiagnosticCategory::Overflow,
                        tok.span_start, tok.span_len,
                        "This vector binding has no valid data table",
                        "Redefine the vector or clear exhausted data storage");
                    return ref;
                }
                ref.table_id = cell.data_table_id;
                ref.length = (uint16_t)cell.value;
                ref.ok = true;
                return ref;
            }
        }
        report_error_at_cat(DiagnosticCategory::Type, tok.span_start, tok.span_len,
            "Expected a vector or data reference",
            "Try: [1 0 1 0] or a defined vector name");
        return ref;
    }

    // Quoted list '(1 0 1 0) — treat as vector
    // TODO: handle quoted lists

    report_error_at_cat(DiagnosticCategory::Type, tok.span_start, tok.span_len,
        "Expected a vector or data reference",
        "Try: [1 0 1 0] or a defined vector name");
    return ref;
}

// ── Top-level build function ────────────────────────────────────────────────

GraphBuildResult build_output_graph(
    NodePool& pool,
    TokenStream& ts,
    CellStore& cells,
    const SourceArena& source,
    const char* source_base,
    StateResourceRegistry* registry,
    SharedLiveEditIDs* shared_ids,
    uint16_t anon_state_context
) {
    GraphBuilder builder(pool, cells, source);
    builder.source_base = source_base;
    builder.registry = registry;
    builder.shared_live_edit_ids = shared_ids;
    builder.anon_state_context = anon_state_context;
    Scope root_scope = {};
    const uint16_t base_t = pool.make_raw_time_load();
    const uint16_t wall_dt = pool.make_dt_load();
    TimeContext ctx = {};
    ctx.t_node = base_t;
    ctx.dt_node = wall_dt;
    ctx.base_t_node = base_t;
    ctx.wall_dt_node = wall_dt;
    ctx.ground_t_node = pool.make_ground_time_load();

    uint16_t root = builder.compile_expr(ts, root_scope, ctx);

    if (builder.has_error) builder.rollback_live_slots();

    // Warning #3: check for live-edit slots allocated but never read in this graph.
    // Walk from root, collect all SlotLoad imm values, then check which freshly
    // allocated slots (those with index >= live_slot_count_at_start) are missing.
    if (!builder.has_error && root != NODE_NONE &&
        pool.live_slot_count > builder.live_slot_count_at_start) {
        // Collect referenced slot indices via DFS from root
        bool slot_referenced[MAX_LIVE_SLOTS] = {};
        uint16_t walk_stack[MAX_TOTAL_NODES];
        uint16_t walk_top = 0;
        bool visited[MAX_TOTAL_NODES] = {};
        walk_stack[walk_top++] = root;
        while (walk_top > 0) {
            uint16_t ni = walk_stack[--walk_top];
            if (ni == NODE_NONE || ni >= pool.node_count || visited[ni]) continue;
            visited[ni] = true;
            const Node& n = pool.nodes[ni];
            if (n.op == NodeOp::SlotLoad) {
                uint16_t slot_idx = (uint16_t)n.imm;
                if (slot_idx < MAX_LIVE_SLOTS) slot_referenced[slot_idx] = true;
            }
            if (n.input_a != NODE_NONE && walk_top < MAX_TOTAL_NODES) walk_stack[walk_top++] = n.input_a;
            if (n.input_b != NODE_NONE && walk_top < MAX_TOTAL_NODES) walk_stack[walk_top++] = n.input_b;
            if (n.input_c != NODE_NONE && walk_top < MAX_TOTAL_NODES) walk_stack[walk_top++] = n.input_c;
        }

        // Emit warnings for unreferenced freshly-allocated slots
        for (uint16_t s = builder.live_slot_count_at_start;
             s < pool.live_slot_count; s++) {
            if (!slot_referenced[s] &&
                builder.diagnostic_count < MAX_DIAGNOSTICS) {
                builder.diagnostics[builder.diagnostic_count++] = {
                    DiagnosticSeverity::Warning,
                    DiagnosticCategory::Boundary,
                    0, 0,
                    "live-edit slot allocated but never read in this signal graph",
                    "Ensure the live-edit value is used in the output expression"
                };
            }
        }
    }

    GraphBuildResult result;
    result.root_node = root;
    memcpy(result.diagnostics, builder.diagnostics,
           builder.diagnostic_count * sizeof(Diagnostic));
    result.diagnostic_count = builder.diagnostic_count;
    result.has_error = builder.has_error;

    // Copy dependency info
    memcpy(result.dep_cells, builder.dep_cells,
           builder.dep_count * sizeof(CellIndex));
    result.dep_count = builder.dep_count;

    return result;
}

} // namespace sig
