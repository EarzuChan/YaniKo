#include "frontend/plugin_host.hpp"
#include <atomic>
#include <algorithm>
#include <stdexcept>

namespace yk {
namespace {
std::atomic<uint64_t> nextHandle{1};
struct Node {
    YkNodeInfo info{};
    std::string name, type, file, text, annotationModule, annotationNamespace, moduleName, namespaceName;
    std::vector<YkHandle> children, candidates;
    uint32_t function = INVALID_LIR_ID;
    bool valid = true;
    std::optional<BuiltExpr> built;
    uint32_t scope = INVALID_LIR_ID;
};
struct Session {
    const LogicalProgram& program;
    const HirModule& mod;
    LogicalBuilder& builder;
    DiagnosticEngine& diag;
    YkPluginContext context = nextHandle++;
    std::unordered_map<YkHandle, Node> nodes;
    std::vector<YkHandle> functions;
    std::string current;
    bool failed = false;
    YkHandle currentHandle = 0;

    Node& get(YkHandle h) {
        auto it = nodes.find(h);
        if (it == nodes.end() || !it->second.valid)
            throw std::runtime_error("invalid or expired node handle");
        return it->second;
    }

    YkHandle add(YkHandle parent, YkNodeKind kind, const std::string& name, const std::string& type, const std::string& file, SourceLoc loc) {
        auto h = nextHandle++;
        auto& node = nodes[h];
        node.name = name;
        node.type = type;
        node.file = file;
        node.info.kind = kind;
        auto& enclosing = get(parent).info;
        node.info.owner = enclosing.kind == YK_NODE_FUNCTION || enclosing.kind == YK_NODE_TYPE ? parent : enclosing.owner;
        node.info.module_name = enclosing.module_name;
        node.info.namespace_name = enclosing.namespace_name;
        node.info.line = loc.line;
        node.info.column = loc.column;
        node.info.is_dependency = get(parent).info.is_dependency;
        get(parent).children.push_back(h);
        return h;
    }

    void annotations(YkHandle parent, const std::vector<HirAnnotation>& list) {
        for (auto& a : list) {
            auto h = add(parent, YK_NODE_ANNOTATION, a.name, mod.types.nameOf(a.annotationType), get(parent).file, a.loc);
            get(h).annotationModule = a.moduleName;
            get(h).annotationNamespace = a.namespaceName;
            for (auto& arg : a.args) {
                auto& n = get(add(h, YK_NODE_ARGUMENT, arg.name, mod.types.nameOf(arg.type), get(parent).file, a.loc));
                n.info.bits = arg.enumOrdinal >= 0 ? static_cast<uint64_t>(arg.enumOrdinal) : arg.type == mod.types.booleanType() ? arg.boolVal : arg.type == mod.types.charType() ? arg.charVal : arg.intBits;
                n.info.floating = arg.floatVal;
                n.text = arg.strVal;
            }
        }
    }
    void expression(YkHandle parent, const SymbolicExpr& e) {
        using K = AstExpr::Kind;
        auto kind = e.kind == K::Call ? YK_NODE_CALL : e.kind == K::IntLit ? YK_NODE_INTEGER : e.kind == K::TypeCheck ? YK_NODE_TYPE_TEST : YK_NODE_EXPRESSION;
        auto h = add(parent, kind, e.name, typeName(e.type.spelling), get(parent).file, e.loc);
        auto& node = get(h);
        node.info.resolution = static_cast<YkResolution>(e.type.resolution);
        node.info.bits = e.integer;
        node.info.floating = e.floating;
        node.text = e.stringValue;
        for (auto id : e.candidates)
            node.candidates.push_back(functions.at(id));
        if (e.target != INVALID_LIR_ID)
            node.info.target = functions.at(e.target);
        node.info.binding = node.info.target ? YK_BINDING_RESOLVED : e.type.resolution == Resolution::PendingDiagnostic ? YK_BINDING_PENDING_DIAGNOSTIC : !e.candidates.empty() ? YK_BINDING_DEPENDENT : YK_BINDING_NONE;
        if (!e.inferredArguments.empty()) {
            for (auto id : e.inferredArguments)
                add(h, YK_NODE_TYPE_ARGUMENT, {}, mod.types.nameOf(id), node.file, e.loc);
        } else {
            auto argument = [&](auto& self, YkHandle parentHandle, const AstTypeName& arg) -> void {
                auto child = add(parentHandle, YK_NODE_TYPE_ARGUMENT, {}, typeName(arg), node.file, arg.loc);
                if (node.info.owner && get(node.info.owner).function != INVALID_LIR_ID)
                    get(child).info.resolution = resolution(program.functions.at(get(node.info.owner).function), arg);
                for (auto& nested : arg.typeArgs)
                    self(self, child, nested);
            };
            for (auto& arg : e.typeArgs)
                argument(argument, h, arg);
        }
        for (auto& operand : e.operands)
            expression(h, operand);
    }
    template <class T> void constraints(YkHandle h, const T& decl) {
        for (auto& p : decl.typeParams)
            add(h, YK_NODE_TYPE_PARAMETER, p.name, p.upperBound.name, get(h).file, p.loc);
        for (auto& c : decl.whereConstraints)
            add(h, YK_NODE_CONSTRAINT, c.paramName, c.bound.name, get(h).file, c.loc);
    }
    static std::string typeName(const AstTypeName& type) {
        std::string result = type.name;
        if (type.isFuncType) {
            result = type.receiverType ? typeName(*type.receiverType) + ".(" : "(";
            for (size_t i = 0; i < type.funcParamTypes.size(); ++i)
                result += (i ? "," : "") + typeName(type.funcParamTypes[i]);
            result += ")->" + (type.funcReturnType ? typeName(*type.funcReturnType) : "Unit");
        } else if (!type.typeArgs.empty()) {
            result += "<";
            for (size_t i = 0; i < type.typeArgs.size(); ++i)
                result += (i ? "," : "") + typeName(type.typeArgs[i]);
            result += ">";
        }
        return result + (type.isNullable ? "?" : "");
    }
    static YkResolution resolution(const LogicalFunction& f, const AstTypeName& t) {
        return static_cast<YkResolution>(declaredResolution(f, t));
    }
    std::string resultType(const LogicalFunction& f) const {
        auto& d = *f.declaration;
        if (d.hasReturnType)
            return typeName(d.returnType);
        if (!d.strippedInferredReturnTypeName.empty())
            return d.strippedInferredReturnTypeName;
        if (!d.isExprBody)
            return "Unit";
        if (f.body && f.body->type.resolution == Resolution::Known)
            return f.body->type.spelling.name;
        return {};
    }
    YkHandle builtNode(YkHandle parent, const BuiltExpr& e) {
        auto kind = e.op == YK_BUILD_CALL ? YK_NODE_CALL : e.op == YK_BUILD_INTEGER ? YK_NODE_INTEGER : e.op == YK_BUILD_EQUAL ? YK_NODE_EQUAL : YK_NODE_EXPRESSION;
        auto target = e.op == YK_BUILD_CALL ? functions.at(e.target) : 0;
        auto h = add(parent, kind, target ? get(target).name : "", e.type, get(parent).file, {});
        get(h).info.target = target;
        if (target)
            get(h).info.binding = YK_BINDING_RESOLVED;
        get(h).info.bits = static_cast<uint32_t>(e.index);
        for (auto& arg : e.operands)
            builtNode(h, arg);
        return h;
    }
    void body(YkHandle h, const LogicalFunction& fn) {
        if (!fn.body)
            return;
        auto parent = h;
        for (auto it = fn.layers.rbegin(); it != fn.layers.rend(); ++it) {
            if (it->op == YK_BODY_REPLACE) {
                builtNode(parent, it->value);
                return;
            }
            parent = add(parent, YK_NODE_BLOCK, {}, resultType(fn), fn.file, fn.declaration->loc);
            auto container = parent;
            if (it->condition) {
                container = add(parent, YK_NODE_GUARD, {}, "Unit", fn.file, fn.declaration->loc);
                builtNode(container, *it->condition);
            } else if (it->op == YK_BODY_EXIT)
                container = add(parent, YK_NODE_DEFER, {}, "Unit", fn.file, fn.declaration->loc);
            builtNode(container, it->value);
        }
        expression(parent, *fn.body);
    }
    void populate() {
        nodes.try_emplace(0);
        for (auto& f : program.functions) {
            auto& d = *f.declaration;
            auto h = add(0, YK_NODE_FUNCTION, d.name, resultType(f), f.file, d.loc);
            auto& n = get(h);
            n.function = static_cast<uint32_t>(functions.size());
            n.info.identity = functions.size() + 1;
            n.info.is_dependency = f.dependency;
            n.moduleName = f.moduleName.empty() ? mod.moduleName : f.moduleName;
            n.namespaceName = f.namespaceName.empty() ? n.moduleName : f.namespaceName;
            n.info.module_name = n.moduleName.c_str();
            n.info.namespace_name = n.namespaceName.c_str();
            n.info.is_inline = d.isInline;
            n.info.has_receiver = f.owner || d.hasReceiver;
            n.info.has_body = f.body.has_value();
            if (d.hasReturnType)
                n.info.resolution = resolution(f, d.returnType);
            else if (d.isExprBody)
                n.info.resolution = f.body ? static_cast<YkResolution>(f.body->type.resolution) : YK_TYPE_DEPENDENT;
            functions.push_back(h);
        }
        std::unordered_map<const AstTypeDecl*, YkHandle> owners;
        for (auto& type : program.types) {
            auto& d = *type.declaration;
            auto h = add(0, YK_NODE_TYPE, d.name, d.name, type.file, d.loc);
            get(h).info.is_dependency = type.dependency;
            owners.emplace(&d, h);
            auto& info = get(h).info;
            info.identity = (uint64_t{1} << 63) | owners.size();
            info.module_name = type.moduleName.c_str();
            info.namespace_name = type.namespaceName.c_str();
            if (type.owner)
                info.owner = owners.at(type.owner);
            annotations(h, type.annotations);
            constraints(h, d);
            for (auto method : type.methods) {
                get(functions.at(method)).info.owner = h;
                get(h).children.push_back(functions.at(method));
            }
        }
        for (size_t i = 0; i < functions.size(); ++i) {
            auto h = functions[i];
            auto& fn = program.functions[i];
            constraints(h, *fn.declaration);
            annotations(h, fn.annotations);
            size_t p = 0;
            for (auto& param : fn.declaration->params) {
                auto ph = add(h, YK_NODE_PARAMETER, param.name, typeName(param.type), fn.file, param.loc);
                get(ph).info.resolution = resolution(fn, param.type);
                if (p < fn.parameterAnnotations.size())
                    annotations(ph, fn.parameterAnnotations[p]);
                ++p;
            }
            if (fn.provider != INVALID_LIR_ID)
                add(h, YK_NODE_HIDDEN_PARAMETER, "$context", resultType(program.functions.at(fn.provider)), fn.file, fn.declaration->loc);
            body(h, fn);
        }
    }
    void invalidate(YkHandle h) {
        auto& node = get(h);
        for (auto child : node.children)
            invalidate(child);
        node.valid = false;
    }
    uint32_t functionId(YkHandle h, bool edit = false) {
        auto& n = get(h);
        if (n.function == INVALID_LIR_ID)
            throw std::runtime_error("expected a function handle");
        if (edit) {
            current = n.name;
            currentHandle = h;
            auto& f = program.functions.at(n.function);
            if (f.dependency)
                throw std::runtime_error("cannot edit a dependency");
            for (auto id : f.instances) {
                auto& instance = mod.functions.at(id);
                if (instance.isNative || instance.isExternal || instance.isBuiltin || instance.isPrelude)
                    throw std::runtime_error("cannot change native, external or builtin ABI");
            }
            if (!f.body)
                throw std::runtime_error("expected a function body");
        }
        return n.function;
    }
    const BuiltExpr& operand(YkHandle h, uint32_t id) {
        auto& n = get(h);
        if (!n.built || n.scope != id)
            throw std::runtime_error("expression belongs to another scope");
        return *n.built;
    }
    void checkAccess(const LogicalFunction& caller, const LogicalFunction& callee) {
        auto& from = *caller.declaration;
        auto& to = *callee.declaration;
        bool exposed = from.visibility == AstVisibility::Public && (from.isInline || !from.typeParams.empty() || (caller.owner && !caller.owner->typeParams.empty()));
        if (exposed && !visibleInPublicInline(to.visibility, callee.published))
            throw std::runtime_error("public template cannot access non-public declaration '" + to.name + "'");
        if ((exposed || caller.published) && callee.privateDependency)
            throw std::runtime_error("private dependency cannot be exposed through '" + to.name + "'");
    }
    YkHandle make(YkHandle h, YkBuildOp op, int32_t index, YkHandle target, const YkHandle* args, size_t count) {
        auto id = functionId(h, true);
        auto& fn = program.functions.at(id);
        BuiltExpr e{op, index, INVALID_LIR_ID};
        if ((count && !args) || (op != YK_BUILD_CALL && target) || (op != YK_BUILD_CALL && count != (op == YK_BUILD_EQUAL ? 2u : 0u)))
            throw std::runtime_error("invalid operands");
        for (size_t i = 0; i < count; ++i)
            e.operands.push_back(operand(args[i], id));
        switch (op) {
        case YK_BUILD_INTEGER:
            e.type = "Int";
            break;
        case YK_BUILD_PARAMETER: {
            auto& p = fn.declaration->params.at(static_cast<size_t>(index));
            e.type = typeName(p.type);
            break;
        }
        case YK_BUILD_HIDDEN:
            if (fn.provider == INVALID_LIR_ID)
                throw std::runtime_error("missing context provider");
            e.type = resultType(program.functions.at(fn.provider));
            break;
        case YK_BUILD_CALL: {
            e.target = functionId(target);
            auto& f = program.functions.at(e.target);
            auto& d = *f.declaration;
            checkAccess(fn, f);
            if (f.owner || d.hasReceiver || !d.typeParams.empty() || d.params.size() != count || (f.dependency && d.visibility != AstVisibility::Public) || (fn.file != f.file && d.visibility == AstVisibility::Private))
                throw std::runtime_error("expected a visible top-level call with matching arity");
            for (size_t i = 0; i < count; ++i) {
                auto& t = d.params[i].type;
                auto expected = typeName(t);
                if (expected != e.operands[i].type)
                    throw std::runtime_error("expected " + expected + ", got " + e.operands[i].type);
            }
            e.type = resultType(f);
            break;
        }
        case YK_BUILD_EQUAL:
            if (e.operands[0].type != e.operands[1].type || e.operands[0].type.empty())
                throw std::runtime_error("expected operands of the same known type");
            e.type = "Boolean";
            break;
        default:
            throw std::runtime_error("unknown build operation");
        }
        if (e.type.empty())
            throw std::runtime_error("cannot use an unresolved type");
        auto handle = builtNode(h, e);
        get(h).children.pop_back();
        get(handle).scope = id;
        get(handle).built = std::move(e);
        return handle;
    }
    int install(YkHandle h, YkBodyOp op, YkHandle v, YkHandle cond) {
        auto id = functionId(h, true);
        auto& f = program.functions.at(id);
        auto& value = operand(v, id);
        if (op < YK_BODY_REPLACE || op > YK_BODY_RETURN_IF || (op == YK_BODY_RETURN_IF) != (cond != 0))
            throw std::runtime_error("invalid body operation");
        auto expected = op == YK_BODY_REPLACE || op == YK_BODY_RETURN_IF ? resultType(f) : "Unit";
        if (expected.empty() || expected != value.type)
            throw std::runtime_error("expected " + expected + ", got " + value.type);
        BodyEdit edit{op, value};
        if (cond) {
            edit.condition = operand(cond, id);
            if (edit.condition->type != "Boolean")
                throw std::runtime_error("expected Boolean condition");
        }
        builder.install(id, std::move(edit));
        auto& children = get(h).children;
        invalidate(children.back());
        children.pop_back();
        body(h, f);
        return 1;
    }
    YkHandle declareUnit(const char* name) {
        if (!name || !*name || std::string_view(name).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != std::string_view::npos || (*name >= '0' && *name <= '9'))
            throw std::runtime_error("invalid generated function name");
        current = name;
        auto id = builder.declareUnit(name);
        auto& f = program.functions.at(id);
        auto h = add(0, YK_NODE_FUNCTION, name, "Unit", f.file, {});
        functions.push_back(h);
        get(h).function = id;
        get(h).info.identity = id + 1;
        auto& n = get(h);
        n.moduleName = n.namespaceName = mod.moduleName;
        n.info.module_name = n.moduleName.c_str();
        n.info.namespace_name = n.namespaceName.c_str();
        get(h).info.has_body = true;
        body(h, f);
        return h;
    }
    int prepend(YkHandle h, YkHandle provider, bool propagate) {
        auto id = functionId(h);
        auto& target = program.functions.at(id);
        currentHandle = h;
        current = get(h).name;
        if (target.dependency || target.slots.empty())
            functionId(h, true);
        auto p = functionId(provider);
        auto& f = program.functions.at(id);
        auto& src = program.functions.at(p);
        checkAccess(f, src);
        auto type = resultType(src);
        if ((src.dependency && src.declaration->visibility != AstVisibility::Public) || (src.file != f.file && src.declaration->visibility == AstVisibility::Private) ||
            (f.declaration->visibility == AstVisibility::Public && src.declaration->visibility != AstVisibility::Public))
            throw std::runtime_error("context provider is not visible to callers");
        if (id == p || f.provider != INVALID_LIR_ID || src.provider != INVALID_LIR_ID || src.owner || src.declaration->hasReceiver || !src.declaration->params.empty() || !src.declaration->typeParams.empty() || type.empty() ||
            type == "Unit" || type == "Nothing")
            throw std::runtime_error("expected a unique zero-argument context provider");
        builder.prepend(id, p, propagate);
        add(h, YK_NODE_HIDDEN_PARAMETER, "$context", type, f.file, f.declaration->loc);
        auto& ch = get(h).children;
        if (f.body)
            std::iter_swap(ch.end() - 1, ch.end() - 2);
        return 1;
    }
    template <class F> int change(YkHandle h, F apply) {
        auto& n = get(h);
        if (n.function == INVALID_LIR_ID)
            throw std::runtime_error("expected a function handle");
        current = n.name;
        if (!program.functions.at(functionId(h, true)).layers.empty())
            throw std::runtime_error("cannot redirect an already wrapped expression");
        if (!apply(n.function)) {
            failed = true;
            return 0;
        }
        invalidate(n.children.back());
        n.children.pop_back();
        expression(h, program.functions.at(n.function).body.value());
        return 1;
    }
    void error(const char* reason) noexcept {
        failed = true;
        try {
            if (currentHandle) {
                auto& n = get(currentHandle);
                diag.error(n.file, {n.info.line, n.info.column}, reason);
            } else
                diag.error({}, reason);
        } catch (...) {
        }
    }
};
thread_local Session* active = nullptr;

template <class F> auto guarded(YkPluginContext context, F f) noexcept -> decltype(f(*active)) {
    auto* s = active;
    if (!s || s->failed)
        return {};
    try {
        if (context != s->context)
            throw std::runtime_error("invalid or expired pass context");
        return f(*s);
    } catch (const std::exception& e) {
        s->error(e.what());
    } catch (...) {
        s->error("plugin operation failed");
    }
    return {};
}

const YkPluginApi api{YK_PLUGIN_ABI_VERSION,
                      [](YkPluginContext c, YkHandle h) { return guarded(c, [&](Session& s) { return s.get(h).children.size(); }); },
                      [](YkPluginContext c, YkHandle h, size_t i) { return guarded(c, [&](Session& s) { return s.get(h).children.at(i); }); },
                      [](YkPluginContext c, YkHandle h, YkNodeInfo* out) {
                          return guarded(c, [&](Session& s) {
                              if (!out || !h)
                                  throw std::runtime_error("expected a node and output buffer");
                              auto& n = s.get(h);
                              *out = n.info;
                              if (n.info.kind == YK_NODE_ANNOTATION) {
                                  out->annotation_module = n.annotationModule.c_str();
                                  out->annotation_namespace = n.annotationNamespace.c_str();
                              }
                              out->name = n.name.c_str();
                              out->file = n.file.c_str();
                              out->type_name = n.type.c_str();
                              out->text = n.text.c_str();
                              out->text_size = n.text.size();
                              out->child_count = n.children.size();
                              out->candidate_count = n.candidates.size();
                              return 1;
                          });
                      },
                      [](YkPluginContext c, YkHandle h, size_t i) { return guarded(c, [&](Session& s) { return s.get(h).candidates.at(i); }); },
                      [](YkPluginContext c, YkHandle h, int32_t v) { return guarded(c, [&](Session& s) { return s.change(h, [&](auto id) { return s.builder.returnInteger(id, v); }); }); },
                      [](YkPluginContext c, YkHandle h, uint32_t p, uint32_t t) { return guarded(c, [&](Session& s) { return s.change(h, [&](auto id) { return s.builder.testParameter(id, p, t); }); }); },
                      [](YkPluginContext c, YkHandle h, uint32_t a, uint32_t p) { return guarded(c, [&](Session& s) { return s.change(h, [&](auto id) { return s.builder.redirectArgument(id, a, p); }); }); },
                      [](YkPluginContext c, YkHandle h, const char* message) {
                          return guarded(c, [&](Session& s) {
                              auto& n = s.get(h);
                              s.current = n.name;
                              s.failed = true;
                              s.diag.error(n.file, {n.info.line, n.info.column}, message ? message : "plugin failed");
                              return 0;
                          });
                      },
                      [](YkPluginContext c, YkHandle h, YkBuildOp op, int32_t index, YkHandle t, const YkHandle* a, size_t n) { return guarded(c, [&](Session& s) { return s.make(h, op, index, t, a, n); }); },
                      [](YkPluginContext c, YkHandle h, YkBodyOp op, YkHandle v, YkHandle cond) { return guarded(c, [&](Session& s) { return s.install(h, op, v, cond); }); },
                      [](YkPluginContext c, const char* name) { return guarded(c, [&](Session& s) { return s.declareUnit(name); }); },
                      [](YkPluginContext c, YkHandle h, YkHandle p, int propagate) { return guarded(c, [&](Session& s) { return s.prepend(h, p, propagate != 0); }); }};
} // namespace

HirModule runPlugins(TypeChecker& checker, const std::vector<ModuleFileInput>& files, std::span<const YkPluginPass> passes, DiagnosticEngine& diag, ModulePlan& plan, std::span<const ModulePlan* const> dependencies,
                     std::unique_ptr<TypeChecker>* outChecker, std::unique_ptr<LogicalProgram>* outProgram) {
    std::vector<LogicalPass> list;
    std::string prefix;
    LogicalPass replay;
    if (!dependencies.empty())
        replay = [&](const LogicalProgram& program, const HirModule&, LogicalBuilder& builder) {
            std::unordered_map<std::string, uint32_t> ids;
            for (uint32_t i = 0; i < program.functions.size(); ++i)
                if (program.functions[i].dependency)
                    ids.emplace(program.functions[i].key, i);
            for (auto* dep : dependencies) {
                auto mapId = [&](uint32_t old) {
                    auto it = ids.find(dep->symbols.at(old));
                    if (it == ids.end()) {
                        diag.error({}, "missing transformed dependency declaration in '" + dep->module + "'");
                        return INVALID_LIR_ID;
                    }
                    return it->second;
                };
                auto rebind = [&](auto& self, BuiltExpr& e) -> void {
                    if (e.op == YK_BUILD_CALL)
                        e.target = mapId(e.target);
                    for (auto& a : e.operands)
                        self(self, a);
                };
                for (auto& edit : dep->edits) {
                    auto it = ids.find(edit.key);
                    if (it == ids.end()) {
                        diag.error({}, "missing transformed declaration in '" + dep->module + "'");
                        return;
                    }
                    auto id = it->second;
                    if (edit.replacement)
                        builder.restore(id, *edit.replacement);
                    if (edit.provider != INVALID_LIR_ID)
                        builder.prepend(id, mapId(edit.provider), edit.propagate);
                    if (diag.hasErrors())
                        return;
                    auto& fn = program.functions.at(id);
                    if (fn.declaration->isInline || !fn.declaration->typeParams.empty() || (fn.owner && !fn.owner->typeParams.empty()))
                        for (auto layer : edit.layers) {
                            rebind(rebind, layer.value);
                            if (layer.condition)
                                rebind(rebind, *layer.condition);
                            if (diag.hasErrors())
                                return;
                            builder.install(id, std::move(layer));
                        }
                }
            }
        };
    for (auto& p : passes) {
        if (p.abi_version != YK_PLUGIN_ABI_VERSION || !p.plugin_name || !p.pass_name || !p.run) {
            diag.error({}, "invalid plugin descriptor or plugin ABI version mismatch");
            return {};
        }
        list.emplace_back([&, p](const LogicalProgram& program, const HirModule& mod, LogicalBuilder& builder) {
            Session session{program, mod, builder, diag};
            session.populate();
            prefix = std::string("plugin '") + p.plugin_name + "', pass '" + p.pass_name + "'";
            struct Restore {
                Session* previous;
                ~Restore() {
                    active = previous;
                }
            } restore{active};
            active = &session;
            try {
                if (!p.run(&api, session.context, p.user_data))
                    session.failed = true;
            } catch (...) {
                session.error("plugin callback threw an exception");
            }
            if (!session.current.empty())
                prefix += ", declaration '" + session.current + "'";
            if (session.failed && !diag.hasErrors())
                diag.error({}, "plugin reported failure");
        });
    }
    list.emplace_back([&](const LogicalProgram& program, const HirModule&, LogicalBuilder&) {
        prefix.clear();
        for (auto& f : program.functions) {
            plan.symbols.push_back(f.key);
            if (f.dependency || f.key.empty() || (f.layers.empty() && f.provider == INVALID_LIR_ID && !program.edits.contains(f.declaration)))
                continue;
            auto& edit = plan.edits.emplace_back(ModulePlan::Edit{f.key, {}, f.layers, f.provider, f.propagate});
            if (program.edits.contains(f.declaration)) {
                edit.replacement = f.body;
                auto detach = [](auto& self, SymbolicExpr& e) -> void {
                    e.origin = nullptr;
                    e.synthesizedAst.reset();
                    e.target = INVALID_LIR_ID;
                    e.inferredArguments.clear();
                    e.argumentKeys.clear();
                    e.type.identity.clear();
                    e.candidates.clear();
                    for (auto& child : e.operands)
                        self(self, child);
                };
                detach(detach, *edit.replacement);
            }
        }
    });
    auto result = checker.checkPasses(files, list, replay, outChecker, outProgram);
    if (!prefix.empty() && diag.hasErrors())
        diag.prefixErrors(prefix + ": ");
    return result;
}
} // namespace yk
