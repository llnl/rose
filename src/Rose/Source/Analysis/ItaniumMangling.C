#include <sage3basic.h>
#include <Rose/Source/Analysis/ItaniumMangling.h>
#include <Rose/Diagnostics.h>
#include <Rose/Source/Analysis/ManglingTranslationUnit.h>

#include <map>
#include <set>
#include <algorithm>
#include <iterator>
#include <vector>
#include <sstream>
#include <stdexcept>
#include <cassert>
#include <cctype>

#include <sageInterfaceAda.h>
#include <sageGeneric.h>

#include <Rose/Source/Analysis/ExternalMangling.h>

// =============================================================================
// CONST-CORRECTNESS STRATEGY
// =============================================================================
//
// SubstitutionTable: Stores const pointers (const SgType*, const SgScopeStatement*)
// - The table never modifies the pointed-to objects
// - No const_cast needed when adding or finding entries
//
// =============================================================================

// =============================================================================
// REVIEW TODOs
// =============================================================================
//
// Comments tagged TODO(itanium-review) mark known deviations from the Itanium C++ ABI and
// other known flaws that remain unresolved.  DONE(itanium-review) records reviewed items
// whose implementation now addresses the issue.  Each item names
//   ABI:  the relevant section of the specification, as "<title> (#anchor)" under
//         https://itanium-cxx-abi.github.io/cxx-abi/abi.html   (chapter 5.1, Mangling)
//   Test: the regression fixture that exercises it (tests repo,
//         tests/nonsmoke/functional/roseTests/Source/Analysis/ItaniumMangling_<name>.cc,
//         golden file ItaniumManglingReference/gcc/ItaniumMangling_<name>.symbols),
//         or states that no test exists yet.
// =============================================================================

namespace
{

template<class Node>
std::string mangleExternalIdentity(const Node* node, const SgSourceFile* translationUnit)
{
    return translationUnit ? Rose::Source::Analysis::mangle(node, *translationUnit)
                           : Rose::Source::Analysis::mangle(node);
}

// =============================================================================
// Itanium C++ ABI Mangling Constants
// =============================================================================

// Core mangling prefixes and delimiters
constexpr const char* const ABI_PREFIX              = "_Z";
constexpr const char* const ABI_NESTED_BEGIN        = "N";
constexpr const char* const ABI_NESTED_END          = "E";
constexpr const char* const ABI_CONST_QUALIFIER     = "K";
constexpr const char* const ABI_VOLATILE_QUALIFIER  = "V";
constexpr const char* const ABI_RESTRICT_QUALIFIER  = "r";

// Type qualifiers
constexpr const char* const ABI_POINTER             = "P";
constexpr const char* const ABI_REFERENCE           = "R";
constexpr const char* const ABI_RVALUE_REFERENCE    = "O";
constexpr const char* const ABI_ARRAY               = "A";
constexpr const char* const ABI_FUNCTION            = "F";
constexpr const char* const ABI_MEMBER_POINTER      = "M";

// Builtin type encodings
constexpr const char* const ABI_TYPE_VOID           = "v";
constexpr const char* const ABI_TYPE_BOOL           = "b";
constexpr const char* const ABI_TYPE_CHAR           = "c";
constexpr const char* const ABI_TYPE_SIGNED_CHAR    = "a";
constexpr const char* const ABI_TYPE_UNSIGNED_CHAR  = "h";
constexpr const char* const ABI_TYPE_WCHAR          = "w";
constexpr const char* const ABI_TYPE_CHAR16         = "Ds";
constexpr const char* const ABI_TYPE_CHAR32         = "Di";
constexpr const char* const ABI_TYPE_SHORT          = "s";
constexpr const char* const ABI_TYPE_UNSIGNED_SHORT = "t";
constexpr const char* const ABI_TYPE_INT            = "i";
constexpr const char* const ABI_TYPE_UNSIGNED_INT   = "j";
constexpr const char* const ABI_TYPE_LONG           = "l";
constexpr const char* const ABI_TYPE_UNSIGNED_LONG  = "m";
constexpr const char* const ABI_TYPE_LONG_LONG      = "x";
constexpr const char* const ABI_TYPE_UNSIGNED_LONG_LONG = "y";
constexpr const char* const ABI_TYPE_SIGNED_INT128  = "n";
constexpr const char* const ABI_TYPE_UNSIGNED_INT128 = "o";
constexpr const char* const ABI_TYPE_FLOAT          = "f";
constexpr const char* const ABI_TYPE_DOUBLE         = "d";
constexpr const char* const ABI_TYPE_LONG_DOUBLE    = "e";
constexpr const char* const ABI_TYPE_FLOAT128       = "g";
constexpr const char* const ABI_TYPE_NULLPTR        = "Dn";
constexpr const char* const ABI_COMPLEX             = "C";
constexpr const char* const ABI_TYPE_ELLIPSIS       = "z";

// Constructor/Destructor encodings
constexpr const char* const ABI_CTOR_COMPLETE       = "C1";
constexpr const char* const ABI_DTOR_COMPLETE       = "D1";

// Special encodings
// Standard substitutions are recognized structurally from the AST below.  They
// are predefined ABI substitutions, not entries in ManglingContext's ordinary
// substitution table.
// ABI: Compression (#mangling-compression)
constexpr const char* const ABI_STD_NAMESPACE       = "St";
constexpr const char* const ABI_STD_ALLOCATOR       = "Sa";
constexpr const char* const ABI_STD_BASIC_STRING    = "Sb";
constexpr const char* const ABI_STD_STRING          = "Ss";
constexpr const char* const ABI_STD_ISTREAM         = "Si";
constexpr const char* const ABI_STD_OSTREAM         = "So";
constexpr const char* const ABI_STD_IOSTREAM        = "Sd";
constexpr const char* const ABI_ANONYMOUS_NAMESPACE = "12_GLOBAL__N_1";
constexpr const char* const ABI_LITERAL_OPERATOR    = "li";

// Local linkage encodings (internal linkage)
// Itanium ABI standard: 'L' prefix for entities with internal linkage
constexpr const char* const ABI_LOCAL_LINKAGE       = "L";

// ROSE Extension for local linkage (using Itanium vendor extension prefix)
// Format: _R<mangled_filename> to disambiguate static symbols across files
// This is a ROSE-specific extension to the Itanium ABI
constexpr const char* const ITANIUM_ROSE_EXT        = "_R";

// =============================================================================
// Cache for mangled names
// =============================================================================

struct CacheKey
{
    const void* ptr;
    int flags;
    const SgSourceFile* translationUnit;

    bool operator<(const CacheKey& other) const
    {
        if (ptr != other.ptr) return ptr < other.ptr;
        if (flags != other.flags) return flags < other.flags;
        return std::less<const SgSourceFile*>{}(translationUnit, other.translationUnit);
    }
};

// TODO(itanium-review): this cache is a mutable global.  It is not thread-safe (unlocked map),
//   keyed on raw node addresses (stale when a node is deleted and its address reused, and never
//   invalidated when a transformation changes the AST), and unbounded.  Returned references
//   dangle after clearItaniumNameCache().  Options: per-project cache owned by the caller,
//   invalidation hook, or return std::string by value.  No test yet.
// PRIORITY: low
std::map<CacheKey, std::string> mangleCache;
std::map<const SgFunctionDeclaration*, std::set<std::string>> concreteFallbackWarnings;

template <class Mangler>
const std::string&
cachedItaniumName(const SgNode& n, int flags, const SgSourceFile* translationUnit, Mangler mangler)
{
    CacheKey key{&n, flags, translationUnit};
    auto found = mangleCache.find(key);
    if (found != mangleCache.end())
        return found->second;

    return mangleCache.emplace(key, mangler()).first->second;
}

// =============================================================================
// Substitution table for name compression
// Per Itanium ABI: S_, S0_, S1_, etc. for previously seen entities
// Tracks both types and scopes (namespaces, classes) for back-references
// SgType and SgScopeStatement both inherit from SgNode, so we store the common base
// =============================================================================

struct SubstitutionEntry
{
    const SgNode* node;
    int templateParameterPosition;

    SubstitutionEntry(const SgNode* n) : node(n), templateParameterPosition(-1) {}
    SubstitutionEntry(const SgType* t) : node(t), templateParameterPosition(-1) {}
    SubstitutionEntry(const SgScopeStatement* s) : node(s), templateParameterPosition(-1) {}
    explicit SubstitutionEntry(int pos) : node(nullptr), templateParameterPosition(pos) {}

    bool matches(const SgType* t) const
    {
        return node == t;
    }

    bool matches(const SgScopeStatement* s) const
    {
        return node == s;
    }

    bool matchesTemplateParameter(int pos) const
    {
        return templateParameterPosition == pos;
    }
};

std::string encodeSequenceId(int value);

// A completed class template-id is a distinct ABI substitution candidate from
// its template prefix.  Node identity cannot represent that candidate: ROSE
// may use different declaration, scope, and canonical-type nodes for the
// same specialization.
struct CompletedClassTemplateKey
{
    const SgTemplateClassDeclaration* templateDeclaration;
    std::string argumentEncoding;

    bool operator<(const CompletedClassTemplateKey& other) const
    {
        if (templateDeclaration != other.templateDeclaration)
            return templateDeclaration < other.templateDeclaration;
        return argumentEncoding < other.argumentEncoding;
    }
};

std::string namespaceSubstitutionIdentity(const SgNamespaceDefinitionStatement& ns)
{
    // Shared types can refer to different scope nodes for the same namespace.
    // A mangling context still has one semantic namespace prefix per TU.
    std::string identity;
    // Cycle detection could be considered if this scope walk gets stuck in
    // an endless loop; normal namespace scopes form an enclosing-scope tree.
    const SgScopeStatement* scope = &ns;
    while (scope && !isSgGlobal(scope))
    {
        if (const auto definition = isSgNamespaceDefinitionStatement(scope))
        {
            const auto declaration = definition->get_namespaceDeclaration();
            const std::string name = declaration->get_isUnnamedNamespace()
                                       ? "<anonymous>" : declaration->get_name().getString();
            identity = std::to_string(name.size()) + ":" + name + identity;
        }
        scope = scope->get_scope();
    }
    return identity;
}

struct SubstitutionTable
{
    bool enabled = true;
    std::map<std::string, int> dependentTypeEntries;
    std::map<std::string, int> dependentPrefixEntries;
    std::vector<SubstitutionEntry> entries;
    std::map<CompletedClassTemplateKey, int> completedClassTemplateEntries;
    std::map<std::string, int> namespaceEntries;

    void clear()
    {
        dependentTypeEntries.clear();
        dependentPrefixEntries.clear();
        entries.clear();
        completedClassTemplateEntries.clear();
        namespaceEntries.clear();
    }

    int find(const SgType* type) const
    {
        if (!enabled) return -1;
        auto found = std::find_if(entries.begin(), entries.end(),
                                  [type](const SubstitutionEntry& entry) { return entry.matches(type); });
        return found == entries.end() ? -1 : static_cast<int>(std::distance(entries.begin(), found));
    }

    int find(const SgScopeStatement* scope) const
    {
        if (!enabled) return -1;
        auto found = std::find_if(entries.begin(), entries.end(),
                                  [scope](const SubstitutionEntry& entry) { return entry.matches(scope); });
        return found == entries.end() ? -1 : static_cast<int>(std::distance(entries.begin(), found));
    }

    int find(const SgNode* node) const
    {
        if (!enabled) return -1;
        auto found = std::find_if(entries.begin(), entries.end(),
                                  [node](const SubstitutionEntry& entry) { return entry.node == node; });
        return found == entries.end() ? -1 : static_cast<int>(std::distance(entries.begin(), found));
    }

    int findNamespace(const SgNamespaceDefinitionStatement& scope) const
    {
        if (!enabled) return -1;
        const auto found = namespaceEntries.find(namespaceSubstitutionIdentity(scope));
        return found == namespaceEntries.end() ? -1 : found->second;
    }

    void addNamespace(const SgNamespaceDefinitionStatement& scope)
    {
        if (!enabled) return;
        namespaceEntries[namespaceSubstitutionIdentity(scope)] = static_cast<int>(entries.size());
        entries.emplace_back(static_cast<const SgNode*>(nullptr));
    }

    int findTemplateParameter(int pos) const
    {
        if (!enabled) return -1;
        auto found = std::find_if(entries.begin(), entries.end(),
                                  [pos](const SubstitutionEntry& entry) { return entry.matchesTemplateParameter(pos); });
        return found == entries.end() ? -1 : static_cast<int>(std::distance(entries.begin(), found));
    }

    void add(const SgType* type)
    {
        if (!enabled) return;
        entries.push_back(SubstitutionEntry(type));
    }

    void add(const SgScopeStatement* scope)
    {
        if (!enabled) return;
        entries.push_back(SubstitutionEntry(scope));
    }

    void add(const SgNode* node)
    {
        if (!enabled) return;
        entries.push_back(SubstitutionEntry(node));
    }

    void addCompletedClassTemplate(const CompletedClassTemplateKey& key)
    {
        if (!enabled) return;
        entries.push_back(SubstitutionEntry(static_cast<const SgNode*>(nullptr)));
        completedClassTemplateEntries[key] = static_cast<int>(entries.size() - 1);
    }

    int findCompletedClassTemplate(const CompletedClassTemplateKey& key) const
    {
        if (!enabled) return -1;
        auto found = completedClassTemplateEntries.find(key);
        return found == completedClassTemplateEntries.end() ? -1 : found->second;
    }

    void addTemplateParameter(int pos)
    {
        if (!enabled) return;
        entries.push_back(SubstitutionEntry(pos));
    }

    std::string encode(int index) const
    {
        if (index == 0) return "S_";
        return "S" + encodeSequenceId(index - 1) + "_";
    }
};

// Unsupported syntax is eligible for a concrete signature fallback. Invalid
// AST invariants and other runtime failures retain their existing errors.
struct UnsupportedItaniumConstruct: std::runtime_error
{
    explicit UnsupportedItaniumConstruct(const std::string& reason): std::runtime_error(reason) {}
};

struct AliasArgumentGroup
{
    bool pack = false;
    std::vector<const SgTemplateArgument*> arguments;
};

struct AliasBindings
{
    std::map<const SgNonrealDecl*, AliasArgumentGroup> types;
    std::map<const SgInitializedName*, AliasArgumentGroup> values;
};

// Per-mangling state is intentionally explicit.  A public mangle operation
// owns one context and passes it through every recursive helper; this avoids
// thread-local state leaking substitutions between otherwise independent calls.
struct ManglingContext {
    explicit ManglingContext(const SgSourceFile* unit = nullptr): translationUnit(unit) {}
    const SgSourceFile* translationUnit;
    SubstitutionTable substitutions;
    int templateParameterPositionOffset = 0;
    bool buildingDependentTypeKey = false;
    bool structuralSignatureTypes = false;
    std::vector<AliasBindings> aliasBindings;
};

/// Itanium sequence identifiers are base 36, with uppercase letters for
/// values above nine.  The caller handles the special zero spelling (S_/T_).
std::string
encodeSequenceId(int value)
{
    ASSERT_require(value >= 0);
    static constexpr char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    std::string result;
    do {
        result.insert(result.begin(), digits[value % 36]);
        value /= 36;
    } while (value != 0);
    return result;
}

// =============================================================================
// Forward declarations
// =============================================================================

std::string mangleType(ManglingContext& context, sg::NotNull<const SgType> type, bool withReturnType, bool withArrayToPointerDecay);
std::string mangleInternalLinkage(sg::NotNull<const SgLocatedNode> node, bool useRoseExtension,
                                 const SgSourceFile* translationUnit);
std::string mangleName(const std::string& name);
std::string mangleTemplateArguments(ManglingContext& context, const SgTemplateArgumentPtrList& args);
std::string mangleDependentExpression(ManglingContext& context, sg::NotNull<const SgExpression> expression, bool booleanArgument = false);
std::string mangleQualifiedName(ManglingContext& context, const SgFunctionDeclaration& decl, bool localLinkage = false);
std::string mangleNestedEncodedName(ManglingContext& context, const SgScopeStatement& scope, const std::string& encodedName, const std::string& memberQualifiers = "", bool localLinkage = false);
std::string mangleNestedName(ManglingContext& context, const SgScopeStatement& scope, const std::string& name, const std::string& memberQualifiers = "", bool localLinkage = false);
std::string mangleFunctionParameters(ManglingContext& context, const SgFunctionDeclaration& funcDecl,
                                     bool arrayToPointerDecay,
                                     const SgFunctionDeclaration* templateInstantiation = nullptr);
std::string standardClassSubstitution(const SgTemplateInstantiationDecl& classDecl);
bool containsDependentType(const SgType& type);

struct BoundAliasArgument
{
    bool found = false;
    std::size_t frame = 0;
    AliasArgumentGroup group;
};

BoundAliasArgument
boundAliasType(const ManglingContext& context, const SgNonrealDecl* declaration)
{
    for (std::size_t i = context.aliasBindings.size(); i > 0; --i)
    {
        const auto found = context.aliasBindings[i - 1].types.find(declaration);
        if (found != context.aliasBindings[i - 1].types.end())
            return {true, i - 1, found->second};
    }
    return {};
}

template<class Encode>
std::string
encodeBoundAliasArgument(ManglingContext& context, const BoundAliasArgument& binding, Encode encode)
{
    // Arguments belong to the environment outside the alias that binds them.
    // This also handles nested uses of the same alias without self-recursion.
    struct RestoreBindings
    {
        ManglingContext& context;
        std::vector<AliasBindings> saved;
        ~RestoreBindings() { context.aliasBindings = std::move(saved); }
    } restore{context, context.aliasBindings};
    context.aliasBindings.resize(binding.frame);
    return encode();
}

AliasBindings
makeAliasBindings(const SgTemplateInstantiationTypedefDeclaration& alias)
{
    const auto declaration = alias.get_templateDeclaration();
    if (!declaration)
        throw UnsupportedItaniumConstruct("Alias template has no parameter declaration");
    const auto& parameters = declaration->get_templateParameters();
    const auto& arguments = alias.get_templateArguments();
    AliasBindings bindings;
    std::size_t argumentIndex = 0;
    unsigned packs = 0;
    for (const auto parameter: parameters)
    {
        if (argumentIndex >= arguments.size())
            throw UnsupportedItaniumConstruct("Alias template is missing an argument or default");
        AliasArgumentGroup group;
        group.pack = arguments[argumentIndex]->get_argumentType() == SgTemplateArgument::start_of_pack_expansion_argument;
        if (group.pack)
        {
            if (++packs > 1)
                throw UnsupportedItaniumConstruct("Multiple alias parameter packs are unsupported");
            ++argumentIndex;
            while (argumentIndex < arguments.size() && arguments[argumentIndex]->get_is_pack_element())
                group.arguments.push_back(arguments[argumentIndex++]);
        }
        else
            group.arguments.push_back(arguments[argumentIndex++]);
        if (parameter->get_parameterType() == SgTemplateParameter::type_parameter)
        {
            const auto type = isSgNonrealType(parameter->get_type());
            const auto formal = type ? isSgNonrealDecl(type->get_declaration()) : nullptr;
            if (!formal || !formal->get_is_template_param())
                throw UnsupportedItaniumConstruct("Alias formal type is not represented as a template parameter");
            // The formal and its uses share this identity even when ROSE puts
            // the parameter's declaration scope under an unexpected class.
            bindings.types[formal] = group;
        }
        else if (parameter->get_parameterType() == SgTemplateParameter::nontype_parameter && parameter->get_initializedName())
            bindings.values[parameter->get_initializedName()] = group;
        else
            throw UnsupportedItaniumConstruct("Unsupported alias template parameter kind");
    }
    if (argumentIndex != arguments.size())
        throw UnsupportedItaniumConstruct("Unmatched alias template arguments");
    return bindings;
}

template<class Encode>
std::string
encodeAlias(ManglingContext& context, const SgTypedefType& type, Encode encode)
{
    const auto alias = isSgTemplateInstantiationTypedefDeclaration(type.get_declaration());
    if (!alias || !containsDependentType(*type.get_base_type())) return encode();
    struct RestoreBindings
    {
        ManglingContext& context;
        std::size_t size;
        ~RestoreBindings() { context.aliasBindings.resize(size); }
    } restore{context, context.aliasBindings.size()};
    context.aliasBindings.push_back(makeAliasBindings(*alias));
    return encode();
}

CompletedClassTemplateKey
completedClassTemplateKey(const SgTemplateInstantiationDecl& classDecl, const ManglingContext& context)
{
    sg::NotNull<const SgTemplateClassDeclaration> templateDecl = classDecl.get_templateDeclaration();

    if (SgTemplateClassDeclaration* first = isSgTemplateClassDeclaration(templateDecl->get_firstNondefiningDeclaration()))
        templateDecl = first;

    // This encoding is solely a semantic identity key.  Use an isolated
    // context so computing it cannot consume candidates in the ABI encoding
    // currently being produced.
    ManglingContext keyContext(context.translationUnit);
    keyContext.aliasBindings = context.aliasBindings;

    return { templateDecl, mangleTemplateArguments(keyContext, classDecl.get_templateArguments()) };
}

// =============================================================================
// Type canonicalization
// =============================================================================

bool
containsDependentExpression(const SgExpression& expression)
{
    if (isSgNonrealRefExp(&expression) || isSgTemplateParameterVal(&expression)) return true;
    if (const auto reference = isSgFunctionParameterRefExp(&expression))
        if (reference->get_parameter_type() && containsDependentType(*reference->get_parameter_type())) return true;
    if (const auto reference = isSgVarRefExp(&expression))
        if (containsDependentType(*reference->get_symbol()->get_declaration()->get_type())) return true;
    if (const auto size = isSgSizeOfOp(&expression))
        if (size->get_operand_type() && containsDependentType(*size->get_operand_type())) return true;
    if (const auto alignment = isSgAlignOfOp(&expression))
        if (alignment->get_operand_type() && containsDependentType(*alignment->get_operand_type())) return true;
    for (const auto child: expression.get_traversalSuccessorContainer())
        if (const auto operand = isSgExpression(child))
            if (containsDependentExpression(*operand)) return true;
    return false;
}

sg::NotNull<const SgType>
getCanonicalType(sg::NotNull<const SgType> type)
{
    // A resolved decltype is an alias of its expression's type, just like a
    // typedef. Dependent decltype calls retain their expression instead.
    // Canonicalize resolved types before substitution lookup so aliases share
    // the underlying type's substitution entry.
    for (;;)
    {
        if (const auto alias = isSgTypedefType(type))
        {
            if (isSgTemplateInstantiationTypedefDeclaration(alias->get_declaration()))
                return type;
            type = alias->get_base_type();
            continue;
        }
        const SgDeclType* declType = isSgDeclType(type);
        if (!declType)
            return type;
        const SgType* base = declType->get_base_type();
        const SgExpression* expression = declType->get_base_expression();
        // Preserve dependent expressions even when their result type is known.
        // Resolving that result alone would discard the template's ABI pattern.
        if ((base && isSgTypeUnknown(base)) || (expression && containsDependentExpression(*expression)))
            return type;
        if (!base || base == type)
            throw std::runtime_error("Unresolved decltype in Itanium mangling");
        type = base;
    }
}

// =============================================================================
// Simple name mangling
// =============================================================================

std::string mangleName(const std::string& name)
{
    std::ostringstream oss;

    oss << name.length() << name;
    return oss.str();
}

std::string mangleTemplateParameterType(int position)
{
    return position <= 0
              ? "T_"
              : "T" + encodeSequenceId(position - 1) + "_";
}

std::string
mangleTemplateParameterUse(ManglingContext& context, int rawPosition, bool applyOffset = true)
{
    // TODO(itanium-review): the offset/fallback heuristic below guesses the parameter level from the
    //   enclosing class template.  Replace with explicit (level, position) from the template parameter.
    //   Test: none dedicated; indirectly ItaniumMangling_templates, ItaniumMangling_ctor_substitution.
    //   ABI:  Template Parameters (#mangle.template-param)
    // PRIORITY: LOW
    int position = rawPosition - (applyOffset ? context.templateParameterPositionOffset : 0);
    if (position < 0)
        position = rawPosition;

    int substIndex = context.substitutions.findTemplateParameter(position);
    if (substIndex >= 0)
        return context.substitutions.encode(substIndex);

    context.substitutions.addTemplateParameter(position);
    return mangleTemplateParameterType(position);
}

// =============================================================================
// Internal linkage (local linkage) detection and mangling
// =============================================================================

std::string roseIdentityToken(const std::string& value)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;

    result.reserve(value.size() * 2);
    for (unsigned char ch : value) {
        result.push_back(hex[ch >> 4]);
        result.push_back(hex[ch & 0x0f]);
    }

    return result;
}

/// Check if a function declaration has static storage (internal linkage)
bool isStaticFunction(const SgFunctionDeclaration& funcDecl)
{
    return Rose::Source::Analysis::functionHasStaticLinkage(funcDecl);
}

/// Check whether a variable declaration has internal linkage.
bool isStaticVariable(const SgVariableDeclaration* varDecl)
{
    // A static data member has class scope but external class-qualified
    // identity; it is not a file-scope internal-linkage variable.
    if (!varDecl || isSgClassDefinition(varDecl->get_scope()))
      return false;

    // Check the storage modifier first.  Namespace-scope const objects also
    // have internal linkage unless an explicit extern declaration overrides it.
    const SgDeclarationModifier& declMod = varDecl->get_declarationModifier();
    const SgStorageModifier& storageMod = declMod.get_storageModifier();
    if (storageMod.isStatic())
        return true;

    if (!isSgGlobal(varDecl->get_scope()) && !isSgNamespaceDefinitionStatement(varDecl->get_scope()))
        return false;

    if (storageMod.isExtern())
        return false;

    return declMod.get_typeModifier().get_constVolatileModifier().isConst();
}

bool
isUnnamedNamespace(const SgNamespaceDeclarationStatement* declaration)
{
    return declaration && declaration->get_isUnnamedNamespace();
}

/// Return whether the ROSE local-linkage marker is needed in addition to the
/// scope encoding.  An anonymous namespace already encodes its internal
/// linkage as _GLOBAL__N_1; ROSE also reports that linkage through isStatic().
/// Therefore that storage flag alone must not cause an additional 'L'.
bool hasLocalLinkageMarker(bool hasStaticStorage, bool inAnonymousNamespace)
{
    return hasStaticStorage && !inAnonymousNamespace;
}

const SgFunctionDeclaration*
isGlobalMainFunction(const SgDeclarationStatement* dcl)
{
    const SgFunctionDeclaration* const func = isSgFunctionDeclaration(dcl);

    bool const globalMain = (  func
                            && func->get_name() == "main"
                            && isSgGlobal(func->get_scope())
                            );

    return globalMain ? func : nullptr;
}

/// Fortran function names are not governed by the Itanium C++ ABI.  Preserve
/// the external spelling used by the established ExternalMangling API instead.
std::string
fortranFunctionName(const SgFunctionDeclaration& declaration)
{
    if (declaration.get_declarationModifier().isBind())
    {
        const std::string binding = declaration.get_binding_label();
        if (!binding.empty())
            return binding;
    }

    std::string name = declaration.get_name().getString();
    std::transform( name.begin(), name.end(), name.begin(),
                    [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); }
                  );

    // Match ExternalMangling's convention.  In particular, names containing
    // an underscore still receive only one trailing underscore.
    return name + "_";
}

/// Check if a scope is or contains an anonymous namespace
/// Returns true if the scope hierarchy includes an anonymous namespace
bool
isInAnonymousNamespace(sg::NotNull<const SgScopeStatement> scope)
{
    if (isSgGlobal(scope))
        return false;

    if (const SgNamespaceDefinitionStatement* nsDef = isSgNamespaceDefinitionStatement(scope))
    {
        SgNamespaceDeclarationStatement* nsDecl = nsDef->get_namespaceDeclaration();
        if (isUnnamedNamespace(nsDecl))
            return true;
    }

    // Recursively check parent scope
    return isInAnonymousNamespace(scope->get_scope());
}

// Initialized names for parameters are not consistently parented below the
// function definition in every ROSE AST.  In particular, a parameter may be
// attached to the declaration's parameter list.  Look for either form before
// falling back to the node's lexical scope.
const SgFunctionDeclaration*
findEnclosingFunctionDeclaration(const SgInitializedName& var)
{
    if (const SgFunctionDeclaration* fundecl = sg::ancestor<SgFunctionDeclaration>(&var))
        return fundecl;

    const SgScopeStatement* scope = var.get_scope();

    while (scope && !isSgGlobal(scope))
    {
        if (const SgFunctionDefinition* definition = isSgFunctionDefinition(scope))
            return definition->get_declaration();

        const SgScopeStatement* parentScope = scope->get_scope();
        if (parentScope == scope)
            break;

        scope = parentScope;
    }

    return nullptr;
}

// ROSE's ExternalMangling distinguishes otherwise identical block-scope
// entities by source location.  The Itanium ABI has no spelling for that
// distinction, so retain it in the existing ROSE suffix namespace.  The
// suffix is deliberately limited to non-linker-visible entities; ordinary
// compiler-visible symbols remain ABI-compatible.
std::string
mangleRoseLocalIdentity(const SgInitializedName& name, const SgSourceFile* translationUnit)
{
    std::string ordinal;

    if (const SgFunctionDeclaration* owner = findEnclosingFunctionDeclaration(name))
    {
        if (SgFunctionParameterList* parameters = owner->get_parameterList())
        {
            const SgInitializedNamePtrList& names = parameters->get_args();
            auto found = std::find(names.begin(), names.end(), &name);

            if (found != names.end())
                ordinal = "_param_" + std::to_string(std::distance(names.begin(), found));
        }
    }

    Sg_File_Info* info = name.get_file_info();
    if (!info || info->isCompilerGenerated())
    {
        // A template instantiation can contain several compiler-generated
        // parameter nodes at the same synthetic position.  Their lexical
        // owner is insufficient: ExternalMangling deliberately gives these
        // nodes distinct identities.  Preserve that established identity in
        // the ROSE-only suffix rather than collapsing it to one ABI spelling.
        std::string externalIdentity;

        try
        {
            externalIdentity = mangleExternalIdentity(&name, translationUnit);
        }
        catch (const std::exception&)
        {
            // The caller only reaches this path for an accepted Itanium node;
            // retain the older stable spelling if ExternalMangling declines.
        }

        return (  std::string(ITANIUM_ROSE_EXT)
               + "local"
               + ordinal
               + ( externalIdentity.empty()
                       ? ""
                       : "_external_" + roseIdentityToken(externalIdentity)
                 )
               );
    }

    std::ostringstream oss;

    oss << ITANIUM_ROSE_EXT << "local_"
        << Rose::Source::Analysis::mangleFilename(info->get_filenameString())
        << "_" << info->get_line()
        << "_" << info->get_col() << ordinal;
    return oss.str();
}

// Parameters and non-static data members have no ABI linker spelling, but
// they are nevertheless first-class ROSE entities.  Give them an explicitly
// ROSE-reserved identity rather than returning the unqualified source name.
// The function signature plus parameter position is stable across translation
// units; likewise, the class-qualified field spelling is stable for a member.
std::string
mangleRoseParameterIdentity(const SgInitializedName& name, const SgFunctionDeclaration& function,
                            const SgSourceFile* translationUnit)
{
    sg::NotNull<const SgFunctionParameterList> parameters = function.get_parameterList();
    const SgInitializedNamePtrList& names = parameters->get_args();
    auto found = std::find(names.begin(), names.end(), &name);

    if (found == names.end())
        throw std::runtime_error("Initialized name is not a function parameter");

    const std::size_t  position = std::distance(names.begin(), found);
    ManglingContext    context(translationUnit);

    // Both operations add substitution candidates.  Keep their order explicit:
    // C++ does not sequence the operands of operator+.
    const std::string  qualifiedName = mangleQualifiedName(context, function);
    const std::string  parameterEncoding = mangleFunctionParameters(context, function, true);
    const std::string  owner = qualifiedName + parameterEncoding;
    std::ostringstream oss;

    oss << ABI_PREFIX << ITANIUM_ROSE_EXT << "param_"
        << owner.length() << owner << "_" << position;

    // This deliberately uses the owning function rather than the parameter's
    // lexical scope: compiler-generated template parameters are sometimes
    // given global scope despite belonging to a function.
    if (isStaticFunction(function) || isInAnonymousNamespace(function.get_scope()))
        oss << mangleRoseLocalIdentity(name, translationUnit)
            << mangleInternalLinkage(&function, true, translationUnit);

    return oss.str();
}

// Declarations such as namespaces, aliases, and class declarations are
// first-class identities to ExternalMangling, although the Itanium ABI does
// not emit a linker symbol for each of them.  Keep those identities in one
// deliberately separate, ROSE-reserved spelling.  The source position is
// included for AST declarations because it is also the tie breaker used by
// ExternalMangling for anonymous and repeated declarations.
std::string
mangleRoseDeclarationIdentity( const SgDeclarationStatement& decl,
                               const std::string& category,
                               const std::string& detail = ""
                             )
{
    std::ostringstream oss;

    oss << ABI_PREFIX << ITANIUM_ROSE_EXT << category;
    if (!detail.empty())
        oss << "_" << detail.length() << detail;

    if (Sg_File_Info* info = decl.get_file_info())
    {
        if (!info->isCompilerGenerated())
            oss << "_" << Rose::Source::Analysis::mangleFilename(info->get_filenameString())
                << "_" << info->get_line() << "_" << info->get_col();
    }

    return oss.str();
}

std::string
mangleRoseExternalDeclarationIdentity( const SgDeclarationStatement& decl,
                                       const std::string& category,
                                       const SgSourceFile* translationUnit
                                     )
{
    try
    {
        return ( std::string(ABI_PREFIX)
               + ITANIUM_ROSE_EXT
               + category
               + "_external_"
               + roseIdentityToken(mangleExternalIdentity(&decl, translationUnit))
               );
    }
    catch (const std::exception&)
    {
        return mangleRoseDeclarationIdentity(decl, category);
    }
}

/// Generate internal linkage suffix for static entities
/// Itanium ABI standard: uses 'L' prefix to indicate internal linkage
/// ROSE extension: adds _R<filename> to disambiguate across translation units
/// @param node The node to get filename from
/// @param useRoseExtension If true, append ROSE extension with filename
std::string
mangleInternalLinkage(sg::NotNull<const SgLocatedNode> node, bool useRoseExtension,
                     const SgSourceFile* translationUnit = nullptr)
{
    if (!useRoseExtension)
        return "";
    if (!translationUnit)
        translationUnit = Rose::Source::Analysis::inferTranslationUnit(*node);
    const std::string filename = Rose::Source::Analysis::translationUnitFilename(translationUnit);
    if (filename.empty())
        throw std::runtime_error("Cannot mangle internal linkage without translation-unit context: " +
                                 node->class_name());
    return Rose::Source::Analysis::itaniumLocalLinkageSuffix(filename);
}

// =============================================================================
// Scope hierarchy building
// =============================================================================

std::vector<const SgScopeStatement*>
getScopeHierarchy(const SgScopeStatement& scope)
{
    if (isSgGlobal(&scope))
        return {};

    // TODO(itanium-review): this borrows an Ada helper (SageInterface::Ada::pathToGlobal) for C++
    //   scope walking; move a language-neutral scope-path helper into SageInterface.
    // PRIORITY: VERY LOW
    const SageInterface::Ada::ScopePath path = SageInterface::Ada::pathToGlobal(scope);

    return std::vector<const SgScopeStatement*>(path.begin(), path.end());
}

std::string
mangleClassUnqualifiedName(ManglingContext& context, const SgClassDeclaration& classDecl)
{
    if (const SgTemplateInstantiationDecl* tmplClass = isSgTemplateInstantiationDecl(&classDecl))
    {
        const std::string templateName = tmplClass->get_templateName().getString();
        if (templateName.empty())
            throw std::runtime_error("Template instantiation has no template name");

        return mangleName(templateName) + mangleTemplateArguments(context, tmplClass->get_templateArguments());
    }

    std::string className = classDecl.get_name().getString();

    // TODO(itanium-review): ASSERT_require may compile out in release builds, and the NotNull
    //   wrappers abort rather than throw, while the public API documents std::runtime_error.
    //   Unify failure reporting; catch (std::exception&) blocks elsewhere in this file also swallow
    //   ExternalMangling failures silently.  No test yet.
    // PRIORITY: LOW
    ASSERT_require(className.find('<') == std::string::npos);
    return mangleName(className);
}

// A class can be encountered either as a type or as an enclosing scope.  A
// defining declaration is not guaranteed for explicit instantiations, so use
// the canonical declaration as the common substitution identity in both
// paths.
const SgNode*
classSubstitutionKey(const SgClassDeclaration& classDecl)
{
    if (SgClassDeclaration* first = isSgClassDeclaration(classDecl.get_firstNondefiningDeclaration()))
        return first;

    return &classDecl;
}

// Local identities use the complete owner name, including ROSE extensions.
// Find the nearest function: a member of a local class may itself own locals.
const SgFunctionDefinition*
localFunctionScope(const std::vector<const SgScopeStatement*>& scopes)
{
    for (const SgScopeStatement* scope : scopes)
        if (const SgFunctionDefinition* function = isSgFunctionDefinition(scope))
            return function;
    return nullptr;
}

// Owned-child positions distinguish repeated local names without depending on
// addresses, query order, or compiler-generated source locations. Prefer the
// defining declaration because synthetic first declarations may not be owned
// traversal children. All members of an outer local class share its anchor.
std::string
localDiscriminator(const SgClassDeclaration& declaration, const SgFunctionDefinition& owner)
{
    const SgNode* anchor = &declaration;
    if (const SgClassDeclaration* definition = isSgClassDeclaration(declaration.get_definingDeclaration()))
        anchor = definition;
    else
        anchor = classSubstitutionKey(declaration);

    std::vector<std::size_t> positions;
    for (const SgNode* node = anchor; node != &owner; node = node->get_parent())
    {
        const SgNode* parent = node->get_parent();
        if (!parent)
            throw UnsupportedItaniumConstruct("Local class has no lexical path to its enclosing function");
        const auto children = parent->get_traversalSuccessorContainer();
        const auto found = std::find(children.begin(), children.end(), node);
        if (found == children.end())
            throw UnsupportedItaniumConstruct("Local class is not an owned child of its lexical parent");
        positions.push_back(std::distance(children.begin(), found));
    }

    // Parent-chain cycle detection could be considered if malformed ASTs cause
    // this walk to get stuck in an endless loop.
    std::ostringstream result;
    for (auto position = positions.rbegin(); position != positions.rend(); ++position)
        result << *position << '_';
    return result.str();
}

std::string
localOwnerName(const SgFunctionDefinition& owner, const SgSourceFile* translationUnit)
{
    const SgFunctionDeclaration* declaration = owner.get_declaration();
    // Always qualify main here: class/type/field APIs have no unique-main
    // option, and their identities must agree across APIs and translation units.
    if (translationUnit)
        return Rose::Source::Analysis::itaniumName(declaration, *translationUnit, true);
    return Rose::Source::Analysis::itaniumName(declaration, true);
}

bool
isStdNamespace(const SgNamespaceDefinitionStatement& ns)
{
    const SgNamespaceDeclarationStatement* declaration = ns.get_namespaceDeclaration();

    return (  declaration
           && declaration->get_name().getString() == "std"
           && isSgGlobal(declaration->get_scope())
           );
}

bool
isDirectStdNamespaceScope(const SgScopeStatement& scope)
{
    if (const SgNamespaceDefinitionStatement* ns = isSgNamespaceDefinitionStatement(&scope))
      return isStdNamespace(*ns);

    return false;
}

// =============================================================================
// Nested name mangling (with member-function qualifiers and local linkage support)
// Format: N [CV/ref qualifiers] <scope1> <scope2> ... [L] <name> E
// The 'L' prefix indicates internal linkage (static functions/variables)
// =============================================================================

template <typename EncodedNameCallback>
std::string
mangleNestedEncodedNameWithCallback( ManglingContext& context,
                                     const SgScopeStatement& scope,
                                     EncodedNameCallback encodeName,
                                     const std::string& memberQualifiers = "",
                                     bool localLinkage = false,
                                     const SgClassDeclaration* localClass = nullptr
                                   )
{
    std::vector<const SgScopeStatement*> scopes = getScopeHierarchy(scope);

    if (const SgFunctionDefinition* owner = localFunctionScope(scopes))
    {
        // Retain only classes inside this function. Namespaces and enclosing
        // classes outside it are already represented by the full owner name.
        std::vector<const SgClassDeclaration*> classes;
        for (const SgScopeStatement* nested : scopes)
        {
            if (nested == owner)
                break;
            if (const SgClassDefinition* definition = isSgClassDefinition(nested))
                classes.push_back(definition->get_declaration());
        }
        const SgClassDeclaration* anchor = classes.empty() ? localClass : classes.back();
        if (!anchor)
            throw UnsupportedItaniumConstruct("Local entity has no class discriminator anchor");
        const std::string ownerName = localOwnerName(*owner, context.translationUnit);
        std::ostringstream result;
        result << "_Rlocal_" << ownerName.size() << '_' << ownerName << '_'
               << localDiscriminator(*anchor, *owner) << ABI_NESTED_BEGIN << memberQualifiers;
        for (auto declaration = classes.rbegin(); declaration != classes.rend(); ++declaration)
        {
            result << mangleClassUnqualifiedName(context, **declaration);
            context.substitutions.add(classSubstitutionKey(**declaration));
        }
        if (localLinkage)
            result << ABI_LOCAL_LINKAGE;
        result << encodeName() << ABI_NESTED_END;
        return result.str();
    }

    // DONE(itanium-review): candidate order.  The ABI numbers candidates in order of appearance:
    //   prefix scopes, then the template prefix (e.g. ns::f, ns::Box), then the template arguments.
    //   Callers compute the encoded name (and thereby register the template arguments) BEFORE
    //   this function registers the prefix scopes, and the template prefix is never registered.
    //   Fix by letting the callback run after the prefix is emitted and registering the
    //   template prefix before the arguments.
    //   Tests: ItaniumMangling_substitution_order (ns::f<ns::A*>, ns::Box<ns::A*>::set),
    //          ItaniumMangling_ctor_substitution (ns::NsBox<ns::Bar*>)
    //   ABI:  Compression (#mangling-compression), Nested Names (#mangle.nested-name),
    //         Names (#mangle.name) for the template-prefix production
    // REBUTTAL(itanium-review): This is no longer true.  Callers provide
    //   encodeName as a callback, which runs only after this function emits
    //   the prefix scopes; class-type callers also register the template
    //   prefix before mangling its arguments.  The dedicated substitution
    //   order and constructor-substitution fixtures cover these cases.

    // Unqualified name - if local linkage, we'll handle 'L' at the top level
    if (scopes.empty())
        return encodeName();

    // The standard-namespace substitution is itself a <prefix>.  A direct
    // member of ::std:: therefore uses St followed by its unqualified name,
    // rather than a nested-name production (NSt...E).  This also supplies the
    // canonical St11char_traitsIcE spelling used by Ss/Si/So/Sd matching.
    if (scopes.size() == 1 && isDirectStdNamespaceScope(*scopes.front()) &&
        memberQualifiers.empty() && !localLinkage)
        return std::string(ABI_STD_NAMESPACE) + encodeName();

    // Nested name: N [CV/ref qualifiers] <prefix> [L] <unqualified-name> E
    std::ostringstream oss;

    oss << ABI_NESTED_BEGIN;
    oss << memberQualifiers;

    // Process scopes outermost first.  A previously registered class is a
    // candidate for its complete qualified prefix, not merely for the class
    // component.  Thus, after seeing ns::A, ns::A::B must use S0_ for ns::A
    // rather than emit substitutions for ns and A separately.
    std::vector<const SgScopeStatement*> outerScopes(scopes.rbegin(), scopes.rend());

    for (std::size_t scopeIndex = 0; scopeIndex < outerScopes.size();)
    {
        std::size_t substitutedThrough = scopeIndex;
        int prefixSubstitution = -1;
        for (std::size_t candidateIndex = outerScopes.size(); candidateIndex > scopeIndex; --candidateIndex)
        {
            const SgClassDefinition* classDef = isSgClassDefinition(outerScopes[candidateIndex - 1]);
            if (!classDef)
                continue;

            sg::NotNull<const SgClassDeclaration> classDecl = classDef->get_declaration();
            int substIndex = -1;

            if (const SgTemplateInstantiationDecl* tmplClass = isSgTemplateInstantiationDecl(classDecl))
                substIndex = context.substitutions.findCompletedClassTemplate(completedClassTemplateKey(*tmplClass, context));
            else
                substIndex = context.substitutions.find(classSubstitutionKey(*classDecl));

            if (substIndex >= 0)
            {
                prefixSubstitution = substIndex;
                substitutedThrough = candidateIndex;
                break;
            }
        }

        if (prefixSubstitution >= 0)
        {
            oss << context.substitutions.encode(prefixSubstitution);
            scopeIndex = substitutedThrough;
            continue;
        }

        const SgScopeStatement* s = outerScopes[scopeIndex++];

        // St is a predefined ABI substitution.  It must win even if this
        // scope was recorded by an older path: predefined substitutions do
        // not consume ordinary substitution-table positions.
        if (const SgNamespaceDefinitionStatement* ns = isSgNamespaceDefinitionStatement(s))
        {
            if (isStdNamespace(*ns))
            {
                // A standard class substitution covers the ::std prefix as
                // well as the class name.  In particular, a member of
                // std::allocator<int> is N Sa Ii E <member> E, not
                // N St 9allocator Ii E <member> E.  This path is distinct
                // from TypeMangler::handle(SgClassType), which covers the
                // same substitutions when the class is used as a type.
                if (scopeIndex < outerScopes.size())
                {
                    if (const SgClassDefinition* nextClass = isSgClassDefinition(outerScopes[scopeIndex]))
                    {
                        if (const SgTemplateInstantiationDecl* nextTemplate = isSgTemplateInstantiationDecl(nextClass->get_declaration()))
                        {
                            std::string standard = standardClassSubstitution(*nextTemplate);

                            if (!standard.empty())
                            {
                                oss << standard;

                                if (standard == ABI_STD_ALLOCATOR || standard == ABI_STD_BASIC_STRING)
                                {
                                    oss << mangleTemplateArguments(context, nextTemplate->get_templateArguments());
                                    context.substitutions.addCompletedClassTemplate(completedClassTemplateKey(*nextTemplate, context));
                                }

                                ++scopeIndex;
                                continue;
                            }
                        }
                    }
                }

                oss << ABI_STD_NAMESPACE;
                continue;
            }
        }

        // Check if this scope is already in the substitution table
        // SubstitutionTable now stores const pointers
        const auto namespaceScope = isSgNamespaceDefinitionStatement(s);
        int substIndex = namespaceScope ? context.substitutions.findNamespace(*namespaceScope)
                                        : context.substitutions.find(s);
        if (substIndex >= 0)
        {
            // Use substitution instead of encoding again
            oss << context.substitutions.encode(substIndex);
        }
        else
        {
            // Encode the scope and add it to substitution table
            if (const SgNamespaceDefinitionStatement* ns = isSgNamespaceDefinitionStatement(s))
            {
                // ROSE getters are const methods returning non-const pointers
                SgNamespaceDeclarationStatement* nsDecl = ns->get_namespaceDeclaration();
                std::string nsName = nsDecl->get_name().getString();

                if (isUnnamedNamespace(nsDecl))
                    oss << ABI_ANONYMOUS_NAMESPACE;
                else
                    oss << mangleName(nsName);

                // The ABI permits the anonymous namespace spelling as a
                // substitution candidate too; omitting it shifts later IDs.
                context.substitutions.addNamespace(*ns);
            }
            else if (const SgClassDefinition* classDef = isSgClassDefinition(s))
            {
                // ROSE getters are const methods returning non-const pointers
                sg::NotNull<const SgClassDeclaration> classDecl = classDef->get_declaration();
                const SgNode* const classKey = classSubstitutionKey(*classDecl);

                if (const SgTemplateInstantiationDecl* tmplClass = isSgTemplateInstantiationDecl(classDecl))
                {
                    const CompletedClassTemplateKey completedKey = completedClassTemplateKey(*tmplClass, context);
                    const int completedIndex = context.substitutions.findCompletedClassTemplate(completedKey);

                    if (completedIndex >= 0)
                    {
                        oss << context.substitutions.encode(completedIndex);
                        continue;
                    }

                    const std::string templateName = tmplClass->get_templateName().getString();

                    if (templateName.empty())
                        throw std::runtime_error("Template instantiation has no template name");

                    // The template prefix is a candidate before its arguments.
                    oss << mangleName(templateName);
                    context.substitutions.add(classKey);
                    oss << mangleTemplateArguments(context, tmplClass->get_templateArguments());
                    context.substitutions.addCompletedClassTemplate(completedKey);
                }
                else
                {
                    oss << mangleClassUnqualifiedName(context, *classDecl);
                    context.substitutions.add(classKey);
                }
            }
        }
    }

    // Add local linkage marker before the unqualified name if needed
    // Format: N<scopes>L<name>E for static in namespace
    if (localLinkage)
    {
        oss << ABI_LOCAL_LINKAGE;
    }

    // Add the unqualified name, already encoded as either a source name or
    // a special-name/operator code.
    oss << encodeName();
    oss << ABI_NESTED_END;

    return oss.str();
}

std::string
mangleNestedEncodedName( ManglingContext& context,
                         const SgScopeStatement& scope,
                         const std::string& encodedName,
                         const std::string& memberQualifiers,
                         bool localLinkage
                       )
{
    return mangleNestedEncodedNameWithCallback( context,
                                                scope,
                                                [&]() { return encodedName; },
                                                memberQualifiers,
                                                localLinkage
                                              );
}

std::string
mangleNestedName( ManglingContext& context,
                  const SgScopeStatement& scope,
                  const std::string& name,
                  const std::string& memberQualifiers,
                  bool localLinkage
                )
{
    return mangleNestedEncodedName(context, scope, mangleName(name), memberQualifiers, localLinkage);
}

std::string
mangleMemberFunctionCvQualifiers(const SgMemberFunctionType& mft)
{
    std::string result;

    if (mft.isVolatileFunc())
        result += ABI_VOLATILE_QUALIFIER;

    if (mft.isConstFunc())
        result += ABI_CONST_QUALIFIER;

    return result;
}

std::string
mangleMemberFunctionRefQualifier(const SgMemberFunctionType& mft)
{
    if (mft.isLvalueReferenceFunc())
        return ABI_REFERENCE;

    if (mft.isRvalueReferenceFunc())
        return ABI_RVALUE_REFERENCE;

    return {};
}

std::string
mangleMemberFunctionQualifiers(const SgMemberFunctionType& mft)
{
    return ( mangleMemberFunctionCvQualifiers(mft)
           + mangleMemberFunctionRefQualifier(mft)
           );
}

const SgTemplateArgumentPtrList*
getTemplateArguments(const SgFunctionDeclaration& funcDecl)
{
    if (const SgTemplateInstantiationFunctionDecl* tmplFunc = isSgTemplateInstantiationFunctionDecl(&funcDecl))
        return &tmplFunc->get_templateArguments();

    if (const SgTemplateInstantiationMemberFunctionDecl* tmplMember = isSgTemplateInstantiationMemberFunctionDecl(&funcDecl))
        return &tmplMember->get_templateArguments();

    return nullptr;
}

std::string
getTemplateInstantiationName(const SgFunctionDeclaration& funcDecl)
{
    std::string templateName;

    if (const SgTemplateInstantiationFunctionDecl* tmplFunc = isSgTemplateInstantiationFunctionDecl(&funcDecl))
        templateName = tmplFunc->get_templateName().getString();
    else if (const SgTemplateInstantiationMemberFunctionDecl* tmplMember = isSgTemplateInstantiationMemberFunctionDecl(&funcDecl))
        templateName = tmplMember->get_templateName().getString();

    if (templateName.empty())
        throw std::runtime_error("Template function instantiation has no template name");

    return templateName;
}

const SgFunctionDeclaration*
getTemplatePatternDeclaration(const SgFunctionDeclaration& funcDecl)
{
    if (const SgTemplateInstantiationFunctionDecl* tmplFunc = isSgTemplateInstantiationFunctionDecl(&funcDecl))
        return tmplFunc->get_templateDeclaration();

    if (const SgTemplateInstantiationMemberFunctionDecl* tmplMember = isSgTemplateInstantiationMemberFunctionDecl(&funcDecl))
        return tmplMember->get_templateDeclaration();

    return nullptr;
}

bool
hasCLinkage(const SgFunctionDeclaration& declaration)
{
    if (declaration.get_linkage() == "C")
        return true;

    const SgFunctionDeclaration* first = isSgFunctionDeclaration(declaration.get_firstNondefiningDeclaration());

    if (first && first->get_linkage() == "C")
        return true;

    const SgFunctionDeclaration* defining = isSgFunctionDeclaration(declaration.get_definingDeclaration());

    return defining && defining->get_linkage() == "C";
}

// =============================================================================
// Operator name mangling and special member functions
// =============================================================================

// DONE(itanium-review): constructors and destructors bypass the regular nested-name path:
//   - the class is not registered as a substitution candidate, so the copy constructor is
//     _ZN3FooC1ERK3Foo instead of _ZN3FooC1ERKS_
//   - the class name is the raw get_name() (no template arguments, no mangleClassUnqualifiedName)
//   - the third copy of the find("unnamed") anonymous-namespace test lives here
//   Route through mangleNestedEncodedName with the C1/D1 code as the unqualified name.
//   Tests: ItaniumMangling_ctor_substitution (Foo, ns::Bar, Box<int>, ns::NsBox<ns::Bar*>),
//          ItaniumMangling_unnamed_like_namespace
//   ABI:  Constructors and Destructors (#mangling-special-ctor-dtor), Compression (#mangling-compression)
// REBUTTAL(itanium-review): This concern is obsolete.  The implementation
//   below delegates to mangleNestedEncodedName, so class scopes are registered
//   as substitution candidates and template/anonymous-class handling is shared
//   with ordinary nested names.  ItaniumMangling_ctor_substitution exercises
//   the relevant constructor encodings.
std::string
mangleSpecialMemberName( ManglingContext& context,
                         const SgScopeStatement& scope,
                         const char* specialName
                       )
{
    return mangleNestedEncodedName(context, scope, specialName);
}

std::string
mangleQualifiedName(ManglingContext& context, const SgFunctionDeclaration& decl, bool localLinkage)
{
    const SgType* conversionTargetType = nullptr;
    std::string   name = decl.get_name().getString();

    if (decl.get_specialFunctionModifier().isConversion())
    {
        sg::NotNull<const SgFunctionType> funcType = decl.get_type();

        conversionTargetType = funcType->get_return_type();
        ASSERT_not_null(conversionTargetType);
    }

    const SgMemberFunctionDeclaration* const   memberFunc = isSgMemberFunctionDeclaration(&decl);
    sg::NotNull<const SgFunctionParameterList> parameters = decl.get_parameterList();
    const std::size_t                          explicitArity = parameters->get_args().size();
    const bool                                 unaryOperator = explicitArity == (memberFunc ? 0 : 1);
    std::string                                specialName;

    // The four operators below have distinct unary and binary productions.
    if (name == "operator+")              specialName = unaryOperator ? "ps" : "pl";
    else if (name == "operator-")         specialName = unaryOperator ? "ng" : "mi";
    else if (name == "operator*")         specialName = unaryOperator ? "de" : "ml";
    else if (name == "operator&")         specialName = unaryOperator ? "ad" : "an";
    else if (name == "operator/")         specialName = "dv";
    else if (name == "operator%")         specialName = "rm";
    else if (name == "operator|")         specialName = "or";
    else if (name == "operator^")         specialName = "eo";
    else if (name == "operator=")         specialName = "aS";
    else if (name == "operator+=")        specialName = "pL";
    else if (name == "operator-=")        specialName = "mI";
    else if (name == "operator*=")        specialName = "mL";
    else if (name == "operator/=")        specialName = "dV";
    else if (name == "operator%=")        specialName = "rM";
    else if (name == "operator&=")        specialName = "aN";
    else if (name == "operator|=")        specialName = "oR";
    else if (name == "operator^=")        specialName = "eO";
    else if (name == "operator<<")        specialName = "ls";
    else if (name == "operator>>")        specialName = "rs";
    else if (name == "operator<<=")       specialName = "lS";
    else if (name == "operator>>=")       specialName = "rS";
    else if (name == "operator==")        specialName = "eq";
    else if (name == "operator!=")        specialName = "ne";
    else if (name == "operator<")         specialName = "lt";
    else if (name == "operator>")         specialName = "gt";
    else if (name == "operator<=")        specialName = "le";
    else if (name == "operator>=")        specialName = "ge";
    else if (name == "operator<=>")       specialName = "ss";
    else if (name == "operator!")         specialName = "nt";
    else if (name == "operator&&")        specialName = "aa";
    else if (name == "operator||")        specialName = "oo";
    else if (name == "operator~")         specialName = "co";
    else if (name == "operator++")        specialName = "pp";
    else if (name == "operator--")        specialName = "mm";
    else if (name == "operator,")         specialName = "cm";
    else if (name == "operator->*")       specialName = "pm";
    else if (name == "operator->")        specialName = "pt";
    else if (name == "operator co_await") specialName = "aw";
    else if (name == "operator()")        specialName = "cl";
    else if (name == "operator[]")        specialName = "ix";
    else if (name == "operator new")      specialName = "nw";
    else if (name == "operator new[]")    specialName = "na";
    else if (name == "operator delete")   specialName = "dl";
    else if (name == "operator delete[]") specialName = "da";

    // Check for user-defined literal operators (C++11)
    // Format: operator"" _suffix  (note: ROSE may include space)
    // Mangling: li<length><suffix>
    if (specialName.empty() && name.find("operator") == 0)
    {
        // Find the quotes;
        size_t const quotePos = name.find("\"\"");
        if (quotePos != std::string::npos)
        {
            // Extract everything after the quotes
            std::string suffix = name.substr(quotePos + 2);
            // Skip any whitespace
            size_t const firstNonSpace = suffix.find_first_not_of(" \t");
            if (firstNonSpace != std::string::npos)
            {
                suffix = suffix.substr(firstNonSpace);
                // Encode as: li<length><suffix>
                std::ostringstream oss;
                oss << ABI_LITERAL_OPERATOR << suffix.length() << suffix;

                specialName = oss.str();
            }
        }
    }

    std::string memberQualifiers;

    // Check for constructor/destructor
    if (const SgMemberFunctionDeclaration* memberFunc = isSgMemberFunctionDeclaration(&decl))
    {
        // ROSE getters are const methods returning non-const pointers
        sg::NotNull<const SgClassDefinition>  classDef = isSgClassDefinition(memberFunc->get_scope());
        sg::NotNull<const SgClassDeclaration> classDecl = classDef->get_declaration();
        std::string                           className = classDecl->get_name().getString();

        // DONE(itanium-review): for a member of a class template instance className is e.g. "Box<int>"
        //   while the constructor is named "Box", so this comparison fails and constructors and
        //   destructors are mangled as ordinary members (_ZN3BoxIiE3BoxEi, _ZN3BoxIiE4~BoxEv instead
        //   of _ZN3BoxIiEC1Ei, _ZN3BoxIiED1Ev).  Compare against the template name for
        //   SgTemplateInstantiationDecl, or use the SgSpecialFunctionModifier flags.
        //   Test: ItaniumMangling_ctor_substitution
        //   ABI:  Constructors and Destructors (#mangling-special-ctor-dtor)
        // The special-function flags remain correct for class-template
        // instantiations, whose class spelling contains arguments while a
        // constructor's source name does not.
        if (memberFunc->get_specialFunctionModifier().isConstructor() || name == className)
            return mangleSpecialMemberName(context, *classDef, ABI_CTOR_COMPLETE);

        if (memberFunc->get_specialFunctionModifier().isDestructor() || name == "~" + className)
            return mangleSpecialMemberName(context, *classDef, ABI_DTOR_COMPLETE);

        sg::NotNull<const SgMemberFunctionType> mft = isSgMemberFunctionType(memberFunc->get_type());

        memberQualifiers = mangleMemberFunctionQualifiers(*mft);
    }

    // ROSE getters are const methods returning non-const pointers
    sg::NotNull<const SgScopeStatement> const scope = decl.get_scope();

    if (conversionTargetType)
    {
        auto typeMangler = [&]() { return std::string("cv") + mangleType(context, conversionTargetType, true, false); };

        return mangleNestedEncodedNameWithCallback(context, *scope, typeMangler, memberQualifiers, localLinkage);
    }

    if (!specialName.empty())
        return mangleNestedEncodedName(context, *scope, specialName, memberQualifiers, localLinkage);


    if (const SgTemplateArgumentPtrList* templateArgs = getTemplateArguments(decl))
    {
        if (!templateArgs->empty())
        {
            // Evaluate the arguments only after the enclosing prefix has been
            // emitted, preserving the ABI's substitution-number order.
            auto templArgGen =
                     [&]() -> std::string
                     {
                         const std::string prefix = mangleName(getTemplateInstantiationName(decl));

                         // A template-id's prefix is a substitution candidate before
                         // its arguments are encoded.  This matters even at global
                         // scope, where mangleNestedEncodedNameWithCallback has no
                         // enclosing scope to register.  For example, in
                         // f<int>(T), the prefix f<int> occupies entry zero and the
                         // repeated T is therefore S0_, rather than S_.
                         context.substitutions.add(&decl);

                         return prefix + mangleTemplateArguments(context, *templateArgs);
                     };

            return mangleNestedEncodedNameWithCallback(context, *scope, templArgGen, memberQualifiers, localLinkage);
        }
    }

    return mangleNestedName(context, *scope, name, memberQualifiers, localLinkage);
}

// =============================================================================
// Top-level function-parameter qualifier stripping
// Top-level const, volatile, and restrict qualifiers don't affect function
// type identity.  Qualifiers nested below a type constructor remain part of
// the encoding, e.g. int* __restrict* is PrPi rather than PPi.
// =============================================================================

sg::NotNull<const SgType>
stripTopLevelFunctionParameterQualifiers(sg::NotNull<const SgType> type)
{
    // Strip only modifiers that qualify the parameter type itself.
    // ROSE isSg* have const overloads
    while (const SgModifierType* modType = isSgModifierType(type))
    {
        const SgTypeModifier& modifier = modType->get_typeModifier();
        const bool skipTopLevelQualifiers = (  modifier.get_constVolatileModifier().isConst()
                                            || modifier.get_constVolatileModifier().isVolatile()
                                            || modifier.isRestrict()
                                            );

        // Top-level qualifiers do not participate in a function type.
        if (!skipTopLevelQualifiers)
          break;

        type = modType->get_base_type();
    }

    return type;
}

// =============================================================================
// Function parameter mangling
// =============================================================================

std::string
mangleFunctionParameterType(ManglingContext& context, sg::NotNull<const SgType> parameterType)
{
    parameterType = stripTopLevelFunctionParameterQualifiers(getCanonicalType(parameterType));
    if (const auto alias = isSgTypedefType(parameterType))
        return encodeAlias(context, *alias, [&]() { return mangleFunctionParameterType(context, alias->get_base_type()); });
    if (const auto nonreal = isSgNonrealType(parameterType))
    {
        const auto binding = boundAliasType(context, isSgNonrealDecl(nonreal->get_declaration()));
        if (binding.found)
        {
            if (binding.group.pack || binding.group.arguments.size() != 1 ||
                binding.group.arguments.front()->get_argumentType() != SgTemplateArgument::type_argument)
                throw UnsupportedItaniumConstruct("Unsupported alias parameter adjustment");
            return encodeBoundAliasArgument(context, binding, [&]()
            {
                return mangleFunctionParameterType(context, binding.group.arguments.front()->get_type());
            });
        }
    }

    // Parameter types undergo exactly one adjustment: an array or function
    // parameter decays to a pointer, but constructors below that pointer keep
    // their own qualifiers and bounds.
    if (isSgFunctionType(parameterType))
        return std::string(ABI_POINTER) + mangleType(context, parameterType, true, false);

    return mangleType(context, parameterType, true, true);
}

int
templateParameterPosition(const SgType& type)
{
    if (const SgTemplateType* templateType = isSgTemplateType(&type))
        return templateType->get_template_parameter_position();

    if (const SgNonrealType* nonrealType = isSgNonrealType(&type))
    {
        const SgNonrealDecl* nonrealDecl = isSgNonrealDecl(nonrealType->get_declaration());
        if (nonrealDecl && nonrealDecl->get_is_template_param())
            return nonrealDecl->get_template_parameter_position() - 1;
    }

    return -1;
}

bool
isTemplateParameterPack(const SgFunctionDeclaration& instantiation, const SgType& parameterType)
{
    const SgType* canonicalType = getCanonicalType(&parameterType);
    if (const auto modifier = isSgModifierType(canonicalType))
        return isTemplateParameterPack(instantiation, *modifier->get_base_type());
    if (const auto pointer = isSgPointerType(canonicalType))
        return isTemplateParameterPack(instantiation, *pointer->get_base_type());
    if (const auto reference = isSgReferenceType(canonicalType))
        return isTemplateParameterPack(instantiation, *reference->get_base_type());
    if (const auto reference = isSgRvalueReferenceType(canonicalType))
        return isTemplateParameterPack(instantiation, *reference->get_base_type());
    if (const auto nonreal = isSgNonrealType(canonicalType))
    {
        const auto declaration = isSgNonrealDecl(nonreal->get_declaration());
        const auto scope = declaration ? declaration->get_scope() : nullptr;
        const auto owner = scope ? isSgNonrealDecl(scope->get_parent()) : nullptr;
        if (declaration && declaration->get_is_class_member() && owner &&
            isTemplateParameterPack(instantiation, *owner->get_type()))
            return true;
        if (declaration)
            for (const auto argument: declaration->get_tpl_args())
                if (argument->get_argumentType() == SgTemplateArgument::type_argument &&
                    isTemplateParameterPack(instantiation, *argument->get_type()))
                    return true;
    }
    const int position = templateParameterPosition(*getCanonicalType(&parameterType));
    if (position < 0)
        return false;

    const SgTemplateArgumentPtrList* arguments = getTemplateArguments(instantiation);
    if (!arguments)
        return false;

    std::size_t argumentIndex = 0;
    for (int parameterIndex = 0; argumentIndex < arguments->size(); ++parameterIndex)
    {
        const SgTemplateArgument* argument = (*arguments)[argumentIndex];
        const bool isPack = argument &&
            argument->get_argumentType() == SgTemplateArgument::start_of_pack_expansion_argument;

        if (parameterIndex == position)
            return isPack;

        ++argumentIndex;
        if (isPack)
        {
            while (argumentIndex < arguments->size() && (*arguments)[argumentIndex] &&
                   (*arguments)[argumentIndex]->get_is_pack_element())
                ++argumentIndex;
        }
    }

    return false;
}

std::string
mangleFunctionParameters( ManglingContext& context,
                          const SgFunctionDeclaration& funcDecl,
                          bool arrayToPointerDecay,
                          const SgFunctionDeclaration* templateInstantiation
                        )
{
    SgFunctionParameterList const* paramList = funcDecl.get_parameterList();
    if (!paramList)
        return ABI_TYPE_VOID;  // No parameters = void

    const SgInitializedNamePtrList& params = paramList->get_args();
    if (params.empty())
        return ABI_TYPE_VOID;  // No parameters = void

    std::ostringstream oss;
    for (sg::NotNull<const SgInitializedName> param : params)
    {
        sg::NotNull<const SgType> paramType = param->get_type();

        // A function parameter declared from a template parameter pack is a
        // pack expansion in the ABI function-type grammar.  The expansion
        // marker applies to the type encoding, e.g. Args... becomes DpT_.
        const bool encodePack = (  param->get_is_parameter_pack()
                                || (templateInstantiation && isTemplateParameterPack(*templateInstantiation, *paramType))
                                );

        if (encodePack)
            oss << "Dp";

        if (arrayToPointerDecay)
            oss << mangleFunctionParameterType(context, paramType);
        else
            oss << mangleType(context, paramType, true, false);
    }

    return oss.str();
}

std::string
mangleTemplateFunctionSignature(ManglingContext& context, const SgFunctionDeclaration& funcDecl)
{
    const SgFunctionDeclaration* patternDecl = getTemplatePatternDeclaration(funcDecl);
    if (!patternDecl && funcDecl.isTemplateFunction() &&
        (isSgTemplateInstantiationFunctionDecl(&funcDecl) || isSgTemplateInstantiationMemberFunctionDecl(&funcDecl)))
        throw UnsupportedItaniumConstruct("Template signature pattern is unavailable");
    if (!patternDecl || !funcDecl.isTemplateFunction())
        return mangleFunctionParameters(context, funcDecl, true);

    // Restore the signature context even when a dependent type is rejected.
    struct RestoreOffset
    {
        int& offset;
        int saved;
        ~RestoreOffset() { offset = saved; }
    } restoreOffset{context.templateParameterPositionOffset, context.templateParameterPositionOffset};
    if (const SgTemplateInstantiationMemberFunctionDecl* tmplMember = isSgTemplateInstantiationMemberFunctionDecl(&funcDecl))
    {
        if (const SgClassDefinition* classDef = isSgClassDefinition(tmplMember->get_scope()))
        {
            if (const SgTemplateInstantiationDecl* tmplClass = isSgTemplateInstantiationDecl(classDef->get_declaration()))
                context.templateParameterPositionOffset = static_cast<int>(tmplClass->get_templateArguments().size());
        }
    }

    std::ostringstream oss;
    if (const SgFunctionType* funcType = patternDecl->get_type())
        oss << mangleType(context, funcType->get_return_type(), true, false);

    oss << mangleFunctionParameters(context, *patternDecl, true, &funcDecl);
    return oss.str();
}

// =============================================================================
// Type mangling (comprehensive)
// Handles all C++ type constructs with substitution support
// Uses ROSE sg::dispatch mechanism for type-based dispatch
// =============================================================================

// =============================================================================
// Constant expression evaluation for array dimensions
// =============================================================================

std::string
extractConstantValue(const SgExpression* expr);

struct ConstantValueExtractor : sg::DispatchHandler<std::string>
{
    void handle(const SgNode& n)                   { SG_UNEXPECTED_NODE(n); }
    void handle(const SgExpression&)               { res = ""; }

    void handle(const SgIntVal& n)                 { res = std::to_string(n.get_value()); }
    void handle(const SgUnsignedLongVal& n)        { res = std::to_string(n.get_value()); }
    void handle(const SgLongIntVal& n)             { res = std::to_string(n.get_value()); }
    void handle(const SgLongLongIntVal& n)         { res = std::to_string(n.get_value()); }
    void handle(const SgShortVal& n)               { res = std::to_string(n.get_value()); }
    void handle(const SgUnsignedIntVal& n)         { res = std::to_string(n.get_value()); }
    void handle(const SgUnsignedLongLongIntVal& n) { res = std::to_string(n.get_value()); }
    void handle(const SgUnsignedShortVal& n)       { res = std::to_string(n.get_value()); }
    void handle(const SgCharVal& n)                { res = std::to_string(static_cast<int>(n.get_value())); }
    void handle(const SgSignedCharVal& n)          { res = std::to_string(static_cast<int>(n.get_value())); }
    void handle(const SgUnsignedCharVal& n)        { res = std::to_string(static_cast<unsigned int>(n.get_value())); }
    void handle(const SgChar16Val& n)              { res = std::to_string(n.get_value()); }
    void handle(const SgChar32Val& n)              { res = std::to_string(n.get_value()); }
    void handle(const SgEnumVal& n)                { res = std::to_string(n.get_value()); }
    void handle(const SgBoolValExp& n)             { res = n.get_value() ? "1" : "0"; }

    void handle(const SgValueExp& n)               { res = n.get_constant_folded_value_as_string(); }
    void handle(const SgCastExp& n)                { res = extractConstantValue(n.get_operand()); }
};

/// Extracts a constant integer value from an expression.  Uses sg::dispatch
/// for literals, folded values, and casts; returns an empty string for values
/// that do not have a compile-time integer representation.
std::string
extractConstantValue(const SgExpression* expr)
{
    // When frontend is called with e_original_expressions_and_folded_values,
    // prefer the alternative expression containing the folded value.
    if (SgExpression* foldedExpr = expr->get_alternativeExpr())
        expr = foldedExpr;

    return sg::dispatch(ConstantValueExtractor(), expr);
}

// DONE(itanium-review): a bound that depends directly on a template parameter
// is encoded as a dependent expression instead of being rejected.  ROSE may
// represent the reference as SgTemplateParameterVal, SgNonrealRefExp, or
// SgVarRefExp; all three forms produce the applicable T<n>_ encoding.
// Test: ItaniumMangling_template_array_bound
// ABI: Array Types (#mangle.array-type), Template Parameters (#mangle.template-param)

/// Encode the restricted dependent expressions permitted as an Itanium array
/// bound.  A template parameter is an <expr> in the array-type grammar, so a
/// parameter such as N is encoded as T_ (or T0_, T1_, ...), rather than as a
/// numeric bound.
///
/// Keep this deliberately narrow.  Compound dependent expressions (N + 1,
/// sizeof(T), etc.) require the general Itanium expression grammar and must
/// not be mistaken for a plain template-parameter reference.
std::string
mangleDependentArrayBound(ManglingContext& context, SgExpression* expr)
{
    // EDG can preserve an otherwise transparent integral conversion around
    // the non-type template parameter.
    if (SgCastExp* castExpr = isSgCastExp(expr))
        return mangleDependentArrayBound(context, castExpr->get_operand());

    if (SgTemplateParameterVal* parameter = isSgTemplateParameterVal(expr))
    {
        const int position = parameter->get_template_parameter_position();
        if (position >= 0)
            return mangleTemplateParameterUse(context, position);

        return "";
    }

    if (const SgVarRefExp* reference = isSgVarRefExp(expr))
    {
        sg::NotNull<const SgVariableSymbol> symbol = reference->get_symbol();
        sg::NotNull<const SgInitializedName> name = symbol->get_declaration();
        sg::NotNull<const SgTemplateParameter> parameter = isSgTemplateParameter(name->get_parent());
        sg::NotNull<const SgNode> owner = parameter->get_parent();

        const SgTemplateParameterPtrList* parameters = nullptr;

        if (const SgTemplateFunctionDeclaration* declaration = isSgTemplateFunctionDeclaration(owner))
            parameters = &declaration->get_templateParameters();
        else if (const SgTemplateMemberFunctionDeclaration* declaration = isSgTemplateMemberFunctionDeclaration(owner))
            parameters = &declaration->get_templateParameters();
        else if (const SgTemplateClassDeclaration* declaration = isSgTemplateClassDeclaration(owner))
            parameters = &declaration->get_templateParameters();

        if (parameters)
        {
            auto found = std::find(parameters->begin(), parameters->end(), parameter);

            if (found != parameters->end())
                return mangleTemplateParameterUse(context,
                                                  static_cast<int>(std::distance(parameters->begin(), found)));
        }
    }

    if (SgNonrealRefExp* reference = isSgNonrealRefExp(expr))
    {
        SgNonrealSymbol* symbol = reference->get_symbol();
        SgNonrealDecl* declaration = symbol ? symbol->get_declaration() : nullptr;

        if (declaration && declaration->get_is_template_param())
        {
            // SgNonrealDecl uses one-based positions; the ABI encoding uses
            // zero-based positions (T_ denotes position zero).
            const int position = declaration->get_template_parameter_position();

            if (position > 0)
                return mangleTemplateParameterUse(context, position - 1);
        }
    }

    return "";
}

std::string
mangleTemplateArgument(ManglingContext& context, sg::NotNull<const SgTemplateArgument> arg)
{
    switch (arg->get_argumentType())
    {
        case SgTemplateArgument::type_argument:
            return mangleType(context, arg->get_type(), true, false);

        case SgTemplateArgument::nontype_argument:
        {
            SgExpression* expr = arg->get_expression();
            if (!expr)
            {
                // ROSE represents a non-type template argument using either
                // an expression or an initialized name.  The latter is a
                // valid AST form, but it needs ABI support beyond the
                // constant-expression encoding implemented below.
                sg::NotNull<const SgInitializedName> initializedName = arg->get_initializedName();
                throw UnsupportedItaniumConstruct( "Itanium mangling does not support non-type template arguments "
                                          "represented by SgInitializedName: "
                                        + initializedName->get_name().getString()
                                        );
            }

            if (const auto reference = isSgVarRefExp(expr))
            {
                const auto declaration = reference->get_symbol()->get_declaration();
                for (std::size_t i = context.aliasBindings.size(); i > 0; --i)
                {
                    const auto found = context.aliasBindings[i - 1].values.find(declaration);
                    if (found == context.aliasBindings[i - 1].values.end()) continue;
                    BoundAliasArgument binding{true, i - 1, found->second};
                    if (binding.group.pack || binding.group.arguments.size() != 1)
                        throw UnsupportedItaniumConstruct("Unsupported non-type alias parameter pack");
                    return encodeBoundAliasArgument(context, binding, [&]()
                    {
                        return mangleTemplateArgument(context, binding.group.arguments.front());
                    });
                }
            }
            std::string value = extractConstantValue(expr);
            if (value.empty())
                return "X" + mangleDependentExpression(context, expr, isSgTypeBool(expr->get_type()) != nullptr) + "E";

            if (!value.empty() && value[0] == '-')
                value = "n" + value.substr(1);

            std::ostringstream oss;
            oss << "L" << mangleType(context, expr->get_type(), true, false) << value << "E";
            return oss.str();
        }

        case SgTemplateArgument::template_template_argument:
        {
            const SgDeclarationStatement* templateDecl = arg->get_templateDeclaration();
            if (const SgTemplateDeclaration* td = isSgTemplateDeclaration(templateDecl))
                return mangleName(td->get_name().getString());

            throw std::runtime_error("Itanium mangling expected SgTemplateDeclaration for "
                                     "template-template argument");
        }

        case SgTemplateArgument::start_of_pack_expansion_argument:
            return "Dp";

        case SgTemplateArgument::argument_undefined:
        default:
            throw std::runtime_error("Itanium mangling: unexpected SgTemplateArgument::get_argumentType");
    }
}

std::string
mangleTemplateArguments(ManglingContext& context, const SgTemplateArgumentPtrList& args)
{
    if (args.empty()) return "";

    std::ostringstream oss;
    std::size_t i = 0;

    oss << "I";
    while (i < args.size())
    {
        sg::NotNull<const SgTemplateArgument> arg = args[i];

        if (arg->get_argumentType() == SgTemplateArgument::start_of_pack_expansion_argument)
        {
            oss << "J";

            ++i;
            while (i < args.size())
            {
                sg::NotNull<const SgTemplateArgument> maybePack = args[i];

                if (!maybePack->get_is_pack_element())
                    break;

                const auto type = maybePack->get_argumentType() == SgTemplateArgument::type_argument
                                ? isSgNonrealType(maybePack->get_type()) : nullptr;
                const auto declaration = type ? isSgNonrealDecl(type->get_declaration()) : nullptr;
                const auto binding = boundAliasType(context, declaration);
                if (binding.found && binding.group.pack)
                {
                    oss << encodeBoundAliasArgument(context, binding, [&]()
                    {
                        std::string result;
                        for (const auto argument: binding.group.arguments)
                            result += mangleTemplateArgument(context, argument);
                        return result;
                    });
                }
                else
                    oss << mangleTemplateArgument(context, maybePack);
                ++i;
            }

            oss << "E";
        }
        else
        {
            oss << mangleTemplateArgument(context, arg);
            ++i;
        }
    }

    oss << "E";
    return oss.str();
}

// Return an ABI standard substitution for a direct member of ::std::, or an
// empty string when no standard substitution applies.  The argument probe
// deliberately uses an isolated context so deciding whether a
// complete standard specialization matches cannot perturb the substitutions
// for the enclosing encoding.
std::string
standardClassSubstitution(const SgTemplateInstantiationDecl& classDecl)
{
    if (!isDirectStdNamespaceScope(*classDecl.get_scope()))
        return {};

    const std::string name = classDecl.get_templateName().getString();

    if (name == "allocator")
        return ABI_STD_ALLOCATOR;

    bool const unabbrevClass = (  name != "basic_string"
                               && name != "basic_istream"
                               && name != "basic_ostream"
                               && name != "basic_iostream"
                               );

    if (unabbrevClass)
        return {};

    ManglingContext   probeContext;
    const std::string arguments = mangleTemplateArguments(probeContext, classDecl.get_templateArguments());

    if (name == "basic_string")
    {
        if (arguments == "IcSt11char_traitsIcESaIcEE")
            return ABI_STD_STRING;

        return ABI_STD_BASIC_STRING;
    }

    if (arguments != "IcSt11char_traitsIcEE")
        return {};

    if (name == "basic_istream")
        return ABI_STD_ISTREAM;

    if (name == "basic_ostream")
        return ABI_STD_OSTREAM;

    return ABI_STD_IOSTREAM;
}

// Helper struct for dispatching type mangling using ROSE sg::dispatch
// Encode the call-expression subset needed by dependent decltype signatures.
// Names in expressions use the ABI's unresolved-name grammar: the callee's
// template prefix is not a type/name substitution candidate. Template argument
// types and the completed decltype type still participate in substitutions.
struct DependentExpressionMangler: sg::DispatchHandler<std::string>
{
    ManglingContext& context;

    bool booleanArgument;
    explicit DependentExpressionMangler(ManglingContext& ctx, bool boolean): context(ctx), booleanArgument(boolean) {}

    void handle(const SgNode& node)
    {
        throw UnsupportedItaniumConstruct("Unsupported dependent expression: " + node.class_name());
    }

    void handle(const SgFunctionCallExp& call)
    {
        res = "cl" + mangleDependentExpression(context, call.get_function());
        const SgExprListExp* arguments = call.get_args();
        if (!arguments)
            throw std::runtime_error("Dependent decltype call has no argument list");
        for (sg::NotNull<const SgExpression> argument: arguments->get_expressions())
            res += mangleDependentExpression(context, argument);
        res += "E";
    }

    void handle(const SgNonrealRefExp& reference)
    {
        const SgNonrealSymbol* symbol = reference.get_symbol();
        const SgNonrealDecl* declaration = symbol ? symbol->get_declaration() : nullptr;
        if (declaration && declaration->get_is_class_member() && !declaration->get_is_nonreal_function())
        {
            const auto scope = declaration->get_scope();
            const auto owner = scope ? isSgNonrealDecl(scope->get_parent()) : nullptr;
            if (!owner || !declaration->get_tpl_args().empty())
                throw UnsupportedItaniumConstruct("Unsupported dependent static-member expression");
            res = "sr" + mangleType(context, owner->get_type(), true, false) + mangleName(declaration->get_name().getString());
            return;
        }
        if (!declaration || !declaration->get_is_nonreal_function())
            throw UnsupportedItaniumConstruct("Dependent expression is not a supported function-template reference");
        if (reference.get_name_qualification_length() || reference.get_global_qualification_required() ||
            declaration->get_is_class_member())
            throw UnsupportedItaniumConstruct("Unsupported qualified function reference in dependent decltype");
        const std::string name = declaration->get_name().getString();
        if (name.empty() || declaration->get_tpl_args().empty())
            throw UnsupportedItaniumConstruct("Dependent decltype function reference lacks its name or template arguments");
        res = mangleName(name) + mangleTemplateArguments(context, declaration->get_tpl_args());
    }

    void handle(const SgCastExp& cast)
    {
        const auto reference = isSgNonrealRefExp(cast.get_operand());
        const auto symbol = reference ? reference->get_symbol() : nullptr;
        const auto declaration = symbol ? symbol->get_declaration() : nullptr;
        if (booleanArgument && isSgTypeBool(cast.get_type()) &&
            cast.get_cast_type() == SgCastExp::e_C_style_cast &&
            cast.get_file_info()->isCompilerGenerated() && declaration && declaration->get_is_class_member())
        {
            // ROSE uses C-style cast nodes for synthesized Boolean conversions.
            // In this narrow template-argument case, the source expression is
            // the dependent static member; GCC does not encode an explicit cast.
            res = mangleDependentExpression(context, cast.get_operand());
            return;
        }
        throw UnsupportedItaniumConstruct("Unsupported explicit or ambiguous cast in dependent expression: SgCastExp");
    }

    void handle(const SgVarRefExp& reference)
    {
        const auto declaration = reference.get_symbol()->get_declaration();
        for (std::size_t i = context.aliasBindings.size(); i > 0; --i)
        {
            const auto found = context.aliasBindings[i - 1].values.find(declaration);
            if (found == context.aliasBindings[i - 1].values.end()) continue;
            BoundAliasArgument binding{true, i - 1, found->second};
            if (binding.group.pack || binding.group.arguments.size() != 1 ||
                !binding.group.arguments.front()->get_expression())
                throw UnsupportedItaniumConstruct("Unsupported non-type alias binding");
            res = encodeBoundAliasArgument(context, binding, [&]()
            {
                return mangleDependentExpression(context, binding.group.arguments.front()->get_expression(), booleanArgument);
            });
            return;
        }
        throw UnsupportedItaniumConstruct("Unsupported unbound variable in dependent expression: SgVarRefExp");
    }

    void integerLiteral(const SgValueExp& value)
    {
        std::string literal = extractConstantValue(&value);
        if (literal.empty())
            throw std::runtime_error("Dependent decltype integer literal has no value");
        if (literal.front() == '-')
            literal = "n" + literal.substr(1);
        res = "L" + mangleType(context, value.get_type(), true, false) + literal + "E";
    }

    void handle(const SgIntVal& value)          { integerLiteral(value); }
    void handle(const SgUnsignedIntVal& value)  { integerLiteral(value); }
    void handle(const SgLongIntVal& value)      { integerLiteral(value); }
    void handle(const SgUnsignedLongVal& value) { integerLiteral(value); }
    void handle(const SgLongLongIntVal& value)  { integerLiteral(value); }
    void handle(const SgUnsignedLongLongIntVal& value) { integerLiteral(value); }
    void handle(const SgBoolValExp& value)      { integerLiteral(value); }
};

std::string
mangleDependentExpression(ManglingContext& context, sg::NotNull<const SgExpression> expression, bool booleanArgument)
{
    return sg::dispatch(DependentExpressionMangler(context, booleanArgument), expression);
}

struct TypeMangler : sg::DispatchHandler<std::string>
{
    ManglingContext& context;
    bool withReturnType;
    bool withArrayToPointerDecay;

    TypeMangler(ManglingContext& manglingContext, bool retType, bool arrayDecay)
    : context(manglingContext), withReturnType(retType), withArrayToPointerDecay(arrayDecay)
    {}

    // non-type node handler
    void handle(const SgNode& n) { SG_UNEXPECTED_NODE(n); }

    void handle(const SgType& n)
    {
        throw UnsupportedItaniumConstruct("Unsupported type in Itanium mangling: " + n.class_name());
    }

    // Builtin types (not substitutable per Itanium ABI)
    void handle(const SgTypeVoid&)             { res = ABI_TYPE_VOID; }
    void handle(const SgTypeBool&)             { res = ABI_TYPE_BOOL; }
    void handle(const SgTypeChar&)             { res = ABI_TYPE_CHAR; }
    void handle(const SgTypeSignedChar&)       { res = ABI_TYPE_SIGNED_CHAR; }
    void handle(const SgTypeUnsignedChar&)     { res = ABI_TYPE_UNSIGNED_CHAR; }
    void handle(const SgTypeWchar&)            { res = ABI_TYPE_WCHAR; }
    void handle(const SgTypeChar16&)           { res = ABI_TYPE_CHAR16; }
    void handle(const SgTypeChar32&)           { res = ABI_TYPE_CHAR32; }
    void handle(const SgTypeShort&)            { res = ABI_TYPE_SHORT; }
    void handle(const SgTypeUnsignedShort&)    { res = ABI_TYPE_UNSIGNED_SHORT; }
    void handle(const SgTypeInt&)              { res = ABI_TYPE_INT; }
    void handle(const SgTypeUnsignedInt&)      { res = ABI_TYPE_UNSIGNED_INT; }
    void handle(const SgTypeLong&)             { res = ABI_TYPE_LONG; }
    void handle(const SgTypeUnsignedLong&)     { res = ABI_TYPE_UNSIGNED_LONG; }
    void handle(const SgTypeLongLong&)         { res = ABI_TYPE_LONG_LONG; }
    void handle(const SgTypeUnsignedLongLong&) { res = ABI_TYPE_UNSIGNED_LONG_LONG; }
    void handle(const SgTypeSigned128bitInteger&) { res = ABI_TYPE_SIGNED_INT128; }
    void handle(const SgTypeUnsigned128bitInteger&) { res = ABI_TYPE_UNSIGNED_INT128; }
    void handle(const SgTypeFloat&)            { res = ABI_TYPE_FLOAT; }
    void handle(const SgTypeDouble&)           { res = ABI_TYPE_DOUBLE; }
    void handle(const SgTypeLongDouble&)       { res = ABI_TYPE_LONG_DOUBLE; }
    void handle(const SgTypeFloat128&)         { res = ABI_TYPE_FLOAT128; }
    void handle(const SgTypeNullptr&)          { res = ABI_TYPE_NULLPTR; }
    void handle(const SgTypeEllipse&)          { res = ABI_TYPE_ELLIPSIS; }

    void handle(const SgTypeDefault& type)
    {
        // The frontend can discard the concrete representation of
        // __builtin_va_list. Preserve ExternalMangling's opaque-type identity
        // without claiming to recover a target-specific ABI spelling.
        const std::string name = type.get_name().getString();
        Rose::Diagnostics::mlog[Sawyer::Message::WARN]
            << "Itanium mangling is incomplete for opaque SgTypeDefault"
            << " (name: '" << name << "'): ROSE may lose the concrete type of"
            << " __builtin_va_list used for varargs; returning a ROSE analysis"
            << " identity instead of a compiler ABI encoding\n";
        res = "_Rdefault_type" + std::to_string(name.size()) + "_" + name;
    }

    void handle(const SgTypeComplex& complexType)
    {
        // Unlike its builtin component, a complex type is substitutable.
        // ABI: Builtin Types and Compression (#mangling-builtin, #mangling-compression).
        if (complexType.get_type_kind())
            throw UnsupportedItaniumConstruct("Unsupported complex kind in Itanium mangling");
        res = std::string(ABI_COMPLEX) + mangleType(context, complexType.get_base_type(), true, false);
        context.substitutions.add(&complexType);
    }

    void handle(const SgAutoType&)             { res = "Da"; }

    void handle(const SgTemplateType& templateType)
    {
        res = mangleTemplateParameterUse(context, templateType.get_template_parameter_position());
    }

    void handle(const SgNonrealType& nonrealType)
    {
        const SgNonrealDecl* nonrealDecl = isSgNonrealDecl(nonrealType.get_declaration());
        if (!nonrealDecl)
            throw std::runtime_error("Nonreal type has no declaration in Itanium mangling");

        if (nonrealDecl->get_is_template_param())
        {
            // EDG positions start at one; the ABI's T_ is zero-indexed.
            const int position = nonrealDecl->get_template_parameter_position();
            if (position <= 0)
                throw std::runtime_error("Invalid template parameter position in Itanium mangling");
            // Nonreal declarations have positions local to their parameter
            // depth. In a partially instantiated member template, outer class
            // parameters are already concrete in the selected pattern.
            res = mangleTemplateParameterUse(context, position - 1, false);
            return;
        }

        const std::string name = nonrealDecl->get_name().getString();
        if (name.empty())
            throw std::runtime_error("Dependent type has no member name in Itanium mangling");

        const SgDeclarationStatement* templateDecl = nonrealDecl->get_templateDeclaration();
        const SgScopeStatement* scope = nonrealDecl->get_scope();
        const SgNonrealDecl* owner = scope ? isSgNonrealDecl(scope->get_parent()) : nullptr;
        if (nonrealDecl->get_is_class_member() && owner)
        {
            // SgDeclarationScope connects a dependent member to its owning
            // type. A nested type contributes its contents as a name prefix,
            // without the N/E wrapper; a substituted prefix stays intact.
            std::string prefixKey;
            if (templateDecl && !context.buildingDependentTypeKey)
            {
                ManglingContext keyContext(context.translationUnit);
                keyContext.templateParameterPositionOffset = context.templateParameterPositionOffset;
                keyContext.aliasBindings = context.aliasBindings;
                keyContext.buildingDependentTypeKey = true;
                keyContext.substitutions.enabled = false;
                prefixKey = mangleType(keyContext, owner->get_type(), true, false) + mangleName(name);
                const auto found = context.substitutions.dependentPrefixEntries.find(prefixKey);
                if (found != context.substitutions.dependentPrefixEntries.end())
                {
                    res = "N" + context.substitutions.encode(found->second)
                        + mangleTemplateArguments(context, nonrealDecl->get_tpl_args()) + "E";
                    context.substitutions.add(&nonrealType);
                    return;
                }
            }

            std::string prefix = mangleType(context, owner->get_type(), true, false);
            if (!prefix.empty() && prefix.front() == 'N' && prefix.back() == 'E')
                prefix = prefix.substr(1, prefix.size() - 2);
            prefix += mangleName(name);
            if (templateDecl)
            {
                if (!prefixKey.empty())
                    context.substitutions.dependentPrefixEntries[prefixKey] = static_cast<int>(context.substitutions.entries.size());
                context.substitutions.add(static_cast<const SgNode*>(nullptr));
                prefix += mangleTemplateArguments(context, nonrealDecl->get_tpl_args());
            }
            res = "N" + prefix + "E";
        }
        else if (templateDecl && !nonrealDecl->get_is_class_member())
        {
            // The template-id lives in a synthetic function-pattern scope;
            // its actual qualification comes from the associated template.
            const SgScopeStatement* templateScope = templateDecl->get_scope();
            if (!templateScope)
                throw UnsupportedItaniumConstruct("Dependent template has no declaration scope in Itanium mangling: " + name);
            const SgDeclarationStatement* first = templateDecl->get_firstNondefiningDeclaration();
            const SgNode* templateKey = first ? first : templateDecl;
            std::string prefixKey;
            int index = context.substitutions.find(templateKey);
            if (!context.buildingDependentTypeKey)
            {
                ManglingContext keyContext(context.translationUnit);
                keyContext.substitutions.enabled = false;
                keyContext.aliasBindings = context.aliasBindings;
                keyContext.buildingDependentTypeKey = true;
                prefixKey = mangleNestedEncodedName(keyContext, *templateScope, mangleName(name));
                const auto found = context.substitutions.dependentPrefixEntries.find(prefixKey);
                if (found != context.substitutions.dependentPrefixEntries.end())
                    index = found->second;
            }
            if (index >= 0)
            {
                // A substitution represents the whole qualified template
                // prefix. Do not repeat its enclosing namespace here.
                res = context.substitutions.encode(index)
                    + mangleTemplateArguments(context, nonrealDecl->get_tpl_args());
                if (!isSgGlobal(templateScope) && !isDirectStdNamespaceScope(*templateScope))
                    res = "N" + res + "E";
            }
            else if (isDirectStdNamespaceScope(*templateScope) && (name == "allocator" || name == "basic_string"))
            {
                res = std::string(name == "allocator" ? ABI_STD_ALLOCATOR : ABI_STD_BASIC_STRING)
                    + mangleTemplateArguments(context, nonrealDecl->get_tpl_args());
            }
            else
            {
                auto encodeTemplate = [&]()
                {
                    // Register the qualified template prefix before arguments.
                    // Its semantic key also covers duplicated declarations
                    // created while parsing the same template in another TU.
                    if (!prefixKey.empty())
                        context.substitutions.dependentPrefixEntries[prefixKey] = static_cast<int>(context.substitutions.entries.size());
                    context.substitutions.add(templateKey);
                    return mangleName(name) + mangleTemplateArguments(context, nonrealDecl->get_tpl_args());
                };
                res = mangleNestedEncodedNameWithCallback(context, *templateScope, encodeTemplate);
            }
        }
        else
        {
            throw UnsupportedItaniumConstruct("Missing structured owner for dependent type in Itanium mangling: " + name);
        }
        context.substitutions.add(&nonrealType);
    }

    // Pointer to member types
    void handle(const SgPointerMemberType& pmType)
    {
        sg::NotNull<const SgType> classType  = pmType.get_class_type();
        sg::NotNull<const SgType> memberType = pmType.get_base_type();
        std::ostringstream        oss;

        oss << ABI_MEMBER_POINTER;
        oss << mangleType(context, classType, true, false);

        if (const SgMemberFunctionType* memberFunctionTy = isSgMemberFunctionType(memberType))
            oss << mangleMemberFunctionCvQualifiers(*memberFunctionTy);

        oss << mangleType(context, memberType, true, false);

        res = oss.str();
        context.substitutions.add(&pmType);
    }

    // Pointer types
    void handle(const SgPointerType& ptrType)
    {
        sg::NotNull<const SgType> baseType = ptrType.get_base_type();

        res = std::string(ABI_POINTER) + mangleType(context, baseType, true, false);
        context.substitutions.add(&ptrType);
    }

    // Reference types
    void handle(const SgReferenceType& refType)
    {
        sg::NotNull<const SgType> baseType = refType.get_base_type();

        res = std::string(ABI_REFERENCE) + mangleType(context, baseType, true, false);
        context.substitutions.add(&refType);
    }

    // Rvalue reference types (C++11)
    void handle(const SgRvalueReferenceType& rrefType)
    {
        sg::NotNull<const SgType> baseType = rrefType.get_base_type();

        res = std::string(ABI_RVALUE_REFERENCE) + mangleType(context, baseType, true, false);
        context.substitutions.add(&rrefType);
    }

    // Const/volatile modifiers
    void handle(const SgModifierType& modType)
    {
        std::string           result;
        const SgTypeModifier& modifier = modType.get_typeModifier();
        bool emitsQualifier = false;

        // The ABI requires qualifiers in r, V, K order.  A modifier that
        // contributes no ABI qualifier is transparent and must not consume a
        // substitution-table entry.
        if (modifier.isRestrict())
        {
            result += ABI_RESTRICT_QUALIFIER;
            emitsQualifier = true;
        }

        if (modifier.get_constVolatileModifier().isVolatile())
        {
            result += ABI_VOLATILE_QUALIFIER;
            emitsQualifier = true;
        }

        if (modifier.get_constVolatileModifier().isConst())
        {
            result += ABI_CONST_QUALIFIER;
            emitsQualifier = true;
        }

        sg::NotNull<const SgType> baseType = modType.get_base_type();

        result += mangleType(context, baseType, withReturnType, withArrayToPointerDecay);
        res = result;
        if (emitsQualifier)
            context.substitutions.add(&modType);
    }

    // Array types
    void handle(const SgArrayType& arrayType)
    {
        if (withArrayToPointerDecay)
        {
            // Decay to pointer; mangleType registers the adjusted pointer candidate
            sg::NotNull<const SgType> baseType = arrayType.get_base_type();

            res = std::string(ABI_POINTER) + mangleType(context, baseType, true, false);
            return;
        }

        if (arrayType.get_is_variable_length_array())
            throw UnsupportedItaniumConstruct("Itanium mangling does not support variable-length array bounds");

        // Mangle as array: A<size>_<element-type>
        std::ostringstream oss;
        oss << ABI_ARRAY;

        // Array dimensions are part of an array type's ABI encoding.  Do
        // not silently omit a bound that we cannot encode: doing so would
        // make distinct pointer-to-array types collide.
        SgExpression* indexExpr = arrayType.get_index();

        if (indexExpr && !isSgNullExpression(indexExpr))
        {
            std::string constantValue = extractConstantValue(indexExpr);
            if (!constantValue.empty())
                oss << constantValue;
            else
            {
                std::string dependentBound = mangleDependentArrayBound(context, indexExpr);
                if (dependentBound.empty())
                    throw UnsupportedItaniumConstruct("Itanium mangling does not support nonconstant array bounds: " +
                                             indexExpr->unparseToString());

                oss << dependentBound;
            }
        }

        // If no size, it's an incomplete array A_<type>
        sg::NotNull<const SgType> baseType = arrayType.get_base_type();

        oss << "_" << mangleType(context, baseType, true, false);
        res = oss.str();
        context.substitutions.add(&arrayType);
    }

    // Function types
    void handle(const SgFunctionType& funcType)
    {
        std::ostringstream oss;
        oss << ABI_FUNCTION;

        if (withReturnType)
        {
            sg::NotNull<const SgType> retType = funcType.get_return_type();
            oss << mangleType(context, retType, true, false);
        }

        // Function parameter arrays always undergo the language-mandated
        // array-to-pointer adjustment, even if this function type is itself
        // nested below a pointer, reference, or another type constructor.
        const SgTypePtrList& paramTypes = funcType.get_arguments();

        if (paramTypes.empty())
        {
            oss << ABI_TYPE_VOID;  // void parameter list
        }
        else
        {
            for (sg::NotNull<const SgType> paramType : paramTypes)
                oss << mangleFunctionParameterType(context, paramType);
        }

        // In a function-type production, a member function's cv qualifiers
        // precede the F (the pointer-to-member handler emits those), whereas
        // its ref qualifier follows the bare function type and precedes E.
        if (const SgMemberFunctionType* memberFunction = isSgMemberFunctionType(&funcType))
            oss << mangleMemberFunctionRefQualifier(*memberFunction);

        oss << "E";
        res = oss.str();
        context.substitutions.add(&funcType);
    }

    // Class/struct/union types
    void handle(const SgClassType& classType)
    {
        sg::NotNull<const SgClassDeclaration>    classDecl  = isSgClassDeclaration(classType.get_declaration());
        const SgTemplateInstantiationDecl* const tmplClass  = isSgTemplateInstantiationDecl(classDecl);
        const SgNode* const                      classKey   = classSubstitutionKey(*classDecl);

        if (tmplClass)
        {
            // The standard substitutions encode either a complete type
            // (Ss/Si/So/Sd) or a template prefix (Sa/Sb).  They must be
            // considered before ordinary name emission.  Sa/Sb template-ids
            // are nevertheless ordinary completed-type candidates after
            // their arguments have been emitted, as required by the ABI.
            std::string standard = standardClassSubstitution(*tmplClass);
            if (!standard.empty())
            {
                bool const stdAbbrev = (  standard == ABI_STD_ALLOCATOR
                                       || standard == ABI_STD_BASIC_STRING
                                       );

                if (stdAbbrev)
                {
                    const CompletedClassTemplateKey completedKey = completedClassTemplateKey(*tmplClass, context);
                    const int abbrevIndex = context.substitutions.findCompletedClassTemplate(completedKey);

                    if (abbrevIndex >= 0)
                    {
                        res = context.substitutions.encode(abbrevIndex);
                        return;
                    }

                    res = standard + mangleTemplateArguments(context, tmplClass->get_templateArguments());
                    context.substitutions.addCompletedClassTemplate(completedKey);
                }
                else
                {
                    res = std::move(standard);
                }

                return;
            }

            const int substIndex = context.substitutions.findCompletedClassTemplate(completedClassTemplateKey(*tmplClass, context));
            if (substIndex >= 0)
            {
                res = context.substitutions.encode(substIndex);
                return;
            }
        }

        const int substIndex = context.substitutions.find(classKey);
        if (substIndex >= 0 && (tmplClass == nullptr))
        {
            res = context.substitutions.encode(substIndex);
            return;
        }

        sg::NotNull<const SgScopeStatement> scope = classDecl->get_scope();

        // Delay the template arguments until the nested-name prefix has been
        // emitted.  The class definition is the canonical substitution key
        // both here and when the class later appears as a scope.
        auto templInstanceFn =
            [&]()
            {
                if (tmplClass)
                {
                    const CompletedClassTemplateKey completedKey = completedClassTemplateKey(*tmplClass, context);
                    const std::string templateName = tmplClass->get_templateName().getString();
                    if (templateName.empty())
                        throw std::runtime_error("Template instantiation has no template name");

                    const std::string prefix = mangleName(templateName);

                    context.substitutions.add(classKey);
                    const std::string result = prefix + mangleTemplateArguments(context, tmplClass->get_templateArguments());

                    // The prefix (ns::Box) and the completed template-id
                    // (ns::Box<ns::A*>) are separate ABI substitution candidates.
                    // A later use of the class type must refer to the latter.
                    context.substitutions.addCompletedClassTemplate(completedKey);
                    return result;
                }

                const std::string result = mangleClassUnqualifiedName(context, *classDecl);
                context.substitutions.add(classKey);

                return result;
            };

        res = mangleNestedEncodedNameWithCallback(context, *scope, templInstanceFn, "", false, classDecl);
        if (localFunctionScope(getScopeHierarchy(*scope)))
            res = std::string(ABI_PREFIX) + res;
        if (isInAnonymousNamespace(scope))
            res += mangleInternalLinkage(classDecl, true, context.translationUnit);
    }

    // Enum types
    void handle(const SgEnumType& enumType)
    {
        sg::NotNull<const SgEnumDeclaration> enumDecl = isSgEnumDeclaration(enumType.get_declaration());
        std::string enumName = enumDecl->get_name().getString();

        if (enumName.empty())
        {
            // TODO(itanium-review): an unnamed enum is not int: it needs the unnamed-type encoding
            //   (Ut_ / Ut<n>_, or the typedef name for linkage purposes), otherwise f(enum{..}) and
            //   f(int) collide.  Anonymous classes instead use whatever name ROSE generated, which
            //   is inconsistent with this.  No dedicated test; see ItaniumMangling_anonymous_enums.
            //   ABI:  Unnamed Type Names (#mangle.unnamed-type-name), Class, Union, Enum Types (#mangling.named)
            // Anonymous enum - treat as int
            // PRIORITY: LOW
            res = ABI_TYPE_INT;
        }
        else
        {
            sg::NotNull<const SgScopeStatement> scope = enumDecl->get_scope();

            res = mangleNestedName(context, *scope, enumName);
            if (isInAnonymousNamespace(scope))
                res += mangleInternalLinkage(enumDecl, true, context.translationUnit);
            context.substitutions.add(&enumType);
        }
    }

    void handle(const SgDeclType& declType)
    {
        const SgExpression* expression = declType.get_base_expression();
        // Calls use DT (general-expression decltype), not Dt (id/member access).
        // Keep other dependent expression forms explicit until implemented.
        if (!expression || !isSgFunctionCallExp(expression))
            throw UnsupportedItaniumConstruct("Unsupported dependent decltype expression in Itanium mangling: " +
                                     (expression ? expression->class_name() : std::string("missing expression")));
        res = "DT" + mangleDependentExpression(context, expression) + "E";
        context.substitutions.add(&declType);
    }

    std::string handleAlias(const SgTypedefType& type)
    {
        return encodeAlias(context, type, [&]()
        {
            return mangleType(context, type.get_base_type(), withReturnType, withArrayToPointerDecay);
        });
    }

    // Typedef types - resolve to canonical type
    void handle(const SgTypedefType& typedefType)
    {
        // Get the canonical (underlying) type and dispatch to its handler
        sg::NotNull<const SgType> baseType = typedefType.get_base_type();

        res = mangleType(context, baseType, withReturnType, withArrayToPointerDecay);
    }
};

// ROSE can create separate type nodes for the same dependent pattern in
// return and parameter positions. Include wrappers in the semantic identity
// so repeated const/reference types also use the ABI's completed candidate.
bool
containsDependentType(const SgType& type)
{
    if (isSgNonrealType(&type) || isSgTemplateType(&type) || isSgDeclType(&type)) return true;
    if (const auto t = isSgTypedefType(&type)) return containsDependentType(*t->get_base_type());
    if (const auto t = isSgFunctionType(&type))
    {
        if (containsDependentType(*t->get_return_type())) return true;
        for (const auto argument: t->get_arguments())
            if (containsDependentType(*argument)) return true;
    }
    if (const auto t = isSgModifierType(&type)) return containsDependentType(*t->get_base_type());
    if (const auto t = isSgPointerType(&type)) return containsDependentType(*t->get_base_type());
    if (const auto t = isSgReferenceType(&type)) return containsDependentType(*t->get_base_type());
    if (const auto t = isSgRvalueReferenceType(&type)) return containsDependentType(*t->get_base_type());
    if (const auto t = isSgArrayType(&type)) return containsDependentType(*t->get_base_type());
    return false;
}

std::string
mangleType(ManglingContext& context, sg::NotNull<const SgType> type, bool withReturnType, bool withArrayToPointerDecay)
{
    if (const auto nonreal = isSgNonrealType(type))
    {
        const auto declaration = isSgNonrealDecl(nonreal->get_declaration());
        const auto binding = boundAliasType(context, declaration);
        if (binding.found)
        {
            if (binding.group.pack || binding.group.arguments.size() != 1 ||
                binding.group.arguments.front()->get_argumentType() != SgTemplateArgument::type_argument)
                throw UnsupportedItaniumConstruct("Alias pack requires a direct template argument expansion");
            return encodeBoundAliasArgument(context, binding, [&]()
            {
                return mangleType(context, binding.group.arguments.front()->get_type(), withReturnType, withArrayToPointerDecay);
            });
        }
    }
    sg::NotNull<const SgType> canonicalType = getCanonicalType(type);
    if (const auto alias = isSgTypedefType(canonicalType))
    {
        TypeMangler mangler(context, withReturnType, withArrayToPointerDecay);
        return mangler.handleAlias(*alias);
    }

    std::string dependentKey;
    if (!context.buildingDependentTypeKey &&
        (containsDependentType(*canonicalType) || (withArrayToPointerDecay && isSgArrayType(canonicalType)) ||
         (context.structuralSignatureTypes && (isSgPointerType(canonicalType) || isSgModifierType(canonicalType) ||
          isSgReferenceType(canonicalType) || isSgRvalueReferenceType(canonicalType) || isSgFunctionType(canonicalType)))))
    {
        // An uncompressed encoding is a structural key, not source spelling.
        // Its isolated context cannot consume substitutions in the real name.
        ManglingContext keyContext(context.translationUnit);
        keyContext.templateParameterPositionOffset = context.templateParameterPositionOffset;
        keyContext.aliasBindings = context.aliasBindings;
        keyContext.buildingDependentTypeKey = true;
        keyContext.substitutions.enabled = false;
        dependentKey = mangleType(keyContext, canonicalType, withReturnType, withArrayToPointerDecay);
        const auto found = context.substitutions.dependentTypeEntries.find(dependentKey);
        if (found != context.substitutions.dependentTypeEntries.end())
            return context.substitutions.encode(found->second);
    }

    // Check for type substitution (compression)
    // Per Itanium ABI, we can substitute previously seen non-builtin types
    // Note: Builtin types are NOT substitutable, but the handlers don't add them
    // to the substitution table, so this check is safe for all types
    // Class template specializations have a semantic completed-template-id
    // identity.  Let the class handler consult it before any raw-node lookup.
    if (isSgClassType(canonicalType))
    {
        TypeMangler mangler(context, withReturnType, withArrayToPointerDecay);
        return sg::dispatch(mangler, canonicalType);
    }

    int substIndex = dependentKey.empty() ? context.substitutions.find(canonicalType) : -1;
    if (substIndex >= 0)
        return context.substitutions.encode(substIndex);

    // Use sg::dispatch to handle the type (including builtins).
    TypeMangler mangler(context, withReturnType, withArrayToPointerDecay);
    const std::string result = sg::dispatch(mangler, canonicalType);
    if (!dependentKey.empty())
    {
        // Transparent modifiers and parameter adjustments need not register
        // a candidate for this node. A template parameter may also reuse an
        // earlier candidate registered while encoding an expression.
        int index = !context.substitutions.entries.empty() && context.substitutions.entries.back().node == canonicalType
                    ? static_cast<int>(context.substitutions.entries.size() - 1) : -1;
        if (const auto nonrealType = isSgNonrealType(canonicalType))
        {
            const auto declaration = isSgNonrealDecl(nonrealType->get_declaration());
            if (declaration && declaration->get_is_template_param())
                index = context.substitutions.findTemplateParameter(declaration->get_template_parameter_position() - 1);
        }
        if (withArrayToPointerDecay && isSgArrayType(canonicalType))
        {
            // Parameter adjustment creates a pointer candidate rather than an
            // array candidate. Repeated adjusted arrays share that pointer key.
            index = static_cast<int>(context.substitutions.entries.size());
            context.substitutions.add(static_cast<const SgNode*>(nullptr));
        }
        if (index >= 0)
            context.substitutions.dependentTypeEntries[dependentKey] = index;
    }
    return result;
}

// Source provenance is a best-effort discriminator for overloads whose
// concrete signatures coincide. It is independent of the internal-linkage TU.
std::string
templateOriginExtension(const SgFunctionDeclaration* pattern)
{
    if (!pattern) return {};
    const SgDeclarationStatement* first = pattern->get_firstNondefiningDeclaration();
    const SgDeclarationStatement* candidates[] = {first, pattern, pattern->get_definingDeclaration()};
    for (const auto candidate: candidates)
    {
        const auto info = candidate ? candidate->get_file_info() : nullptr;
        if (!info || info->isCompilerGenerated() || info->isFrontendSpecific() || info->get_line() <= 0)
            continue;
        const std::string filename = info->get_filenameString();
        if (filename.empty() || filename == "compilerGenerated" || filename == "NULL_FILE" || filename == "transformation") continue;
        const std::string origin = Rose::Source::Analysis::mangleFilename(filename) + "_" +
                                   std::to_string(info->get_line()) + "_" + std::to_string(info->get_col());
        return "_Rtemplate_origin_" + std::to_string(origin.size()) + "_" + origin;
    }
    return {};
}

std::string
mangleSignatureWithConcreteFallback(ManglingContext& prefixContext, const SgFunctionDeclaration& function)
{
    // Mutations made while trying the dependent signature must not escape on
    // failure. The prefix remains complete; no unfinished type text is reused.
    ManglingContext signatureContext(prefixContext);
    try
    {
        return mangleTemplateFunctionSignature(signatureContext, function);
    }
    catch (const UnsupportedItaniumConstruct& error)
    {
        if (!isSgTemplateInstantiationFunctionDecl(&function) && !isSgTemplateInstantiationMemberFunctionDecl(&function))
            throw;
        ManglingContext concreteContext(prefixContext.translationUnit);
        concreteContext.structuralSignatureTypes = true;
        const SgFunctionType* type = function.get_type();
        if (!type)
            throw std::runtime_error("Concrete signature fallback has no function type");
        std::string concrete;
        if (const auto member = isSgMemberFunctionType(type))
            concrete = mangleMemberFunctionCvQualifiers(*member);
        // Any error here propagates; this encoding has no recursive fallback.
        concrete += mangleType(concreteContext, type, true, false);
        const SgFunctionDeclaration* pattern = getTemplatePatternDeclaration(function);
        const std::string origin = templateOriginExtension(pattern);
        const std::string result = "_Rconcrete_signature_" + std::to_string(concrete.size()) + "_" + concrete + origin;
        const auto first = pattern ? isSgFunctionDeclaration(pattern->get_firstNondefiningDeclaration()) : nullptr;
        const SgFunctionDeclaration* warningKey = first ? first : (pattern ? pattern : &function);
        if (concreteFallbackWarnings[warningKey].insert(error.what()).second)
        {
            Rose::Diagnostics::mlog[Sawyer::Message::WARN]
                << "Itanium mangling is incomplete for " << function.get_name().getString()
                << ": " << error.what() << "; using ROSE concrete-signature extension " << result;
            if (origin.empty())
                Rose::Diagnostics::mlog[Sawyer::Message::WARN]
                    << "; template source origin is unavailable, so equal concrete signatures can collide";
            Rose::Diagnostics::mlog[Sawyer::Message::WARN] << "\n";
        }
        return result;
    }
}

} // anonymous namespace

// =============================================================================
// Public API implementation
// =============================================================================

namespace Rose::Source::Analysis
{

namespace {

std::string
mangleDeclaration(const SgDeclarationStatement& n, bool withUniqueMain, const SgSourceFile* translationUnit)
{
    std::string result;

    // Get the first non-defining declaration (canonical declaration)
    // ROSE getters are const methods returning non-const pointers
    const SgDeclarationStatement* decl = &n;
    const bool isTemplateInstantiationDecl = (  isSgTemplateInstantiationFunctionDecl(decl)
                                             || isSgTemplateInstantiationMemberFunctionDecl(decl)
                                             );

    if (!isTemplateInstantiationDecl)
    {
        if (SgDeclarationStatement* firstNonDef = n.get_firstNondefiningDeclaration())
            decl = firstNonDef;
    }

    // The program entry point has C linkage spelling even in C++.
    // withUniqueMain is a ROSE extension for projects that contain more than
    // one input translation unit with an entry point.
    if (/*const SgFunctionDeclaration* funcDecl =*/ isGlobalMainFunction(decl))
    {
        result = "main";

        if (withUniqueMain)
            result += mangleInternalLinkage(&n, true, translationUnit);

        return result;
    }

    // The Itanium ABI applies to C++, not Fortran.  Return the Fortran
    // linker spelling so this API remains compatible with ExternalMangling.
    if (SageInterface::is_Fortran_language())
    {
        if (const SgFunctionDeclaration* funcDecl = isSgFunctionDeclaration(decl))
            return fortranFunctionName(*funcDecl);
    }

    // Condition 1: Check for C language source file
    if (SageInterface::is_C_language())
    {
        // TODO(itanium-review): is_C_language() is a project-global query, so a project mixing C and
        //   C++ sources mangles C++ functions as C (or the reverse).  Decide per declaration/file.
        // C language - no mangling
        // PRIORITY: LOW
        if (const SgFunctionDeclaration* funcDecl = isSgFunctionDeclaration(decl))
        {
            // ROSE getters are const methods returning non-const pointers
            result = funcDecl->get_name().getString();

            // C has no ABI mangling, but a file-scope static function has
            // internal linkage and therefore needs a ROSE-local identity
            // when multiple C translation units are analyzed together.
            if (isStaticFunction(*funcDecl))
            {
                sg::NotNull<const SgFunctionDeclaration> origDecl = isSgFunctionDeclaration(&n);
                result += mangleInternalLinkage(origDecl, true, translationUnit);
            }

            return result;
        }
    }

    // TODO(itanium-review): SgTemplateFunctionDeclaration and SgTemplateMemberFunctionDeclaration
    //   derive from SgFunctionDeclaration and are mangled here like ordinary functions
    //   (e.g. _Z3fooT_), producing a plausible but non-ABI name for a template pattern, which has
    //   no linker identity.  Reject or give them the ROSE-extension identity (see
    //   mangleRoseExternalDeclarationIdentity).  The reference driver skips them today.
    //   ABI:  Names (#mangle.name)
    // PRIORITY: LOW
    if (const SgFunctionDeclaration* funcDecl = isSgFunctionDeclaration(decl))
    {
        // Condition 2: Check for C linkage (extern "C").  Linkage may live
        // on a redeclaration rather than the declaration selected above.
        sg::NotNull<const SgFunctionDeclaration> origDecl = isSgFunctionDeclaration(&n);
        if (hasCLinkage(*origDecl) || hasCLinkage(*funcDecl))
        {
            // C linkage - no mangling
            result = funcDecl->get_name().getString();
            const bool internal = isStaticFunction(*funcDecl) ||
                                  isInAnonymousNamespace(funcDecl->get_scope());
            if (internal)
                result += mangleInternalLinkage(origDecl, true, translationUnit);
            return result;
        }

        // Mangle C++ function
        std::ostringstream oss;
        oss << ABI_PREFIX;

        // Anonymous namespaces encode internal linkage themselves as
        // _GLOBAL__N_1; do not add a redundant local-linkage marker.
        const SgScopeStatement* funcScope = funcDecl->get_scope();
        bool inAnonNS = isInAnonymousNamespace(funcScope);
        bool hasLocalLinkage = hasLocalLinkageMarker(isStaticFunction(*funcDecl), inAnonNS);

        // Get the scope to determine if this is at global level
        bool isGlobalScope = (isSgGlobal(funcScope) != nullptr);

        // For global static functions: add 'L' right after _Z
        // For namespaced static functions: 'L' will be added inside nested name by mangleQualifiedName
        if (hasLocalLinkage && isGlobalScope)
            oss << ABI_LOCAL_LINKAGE;

        ManglingContext context(translationUnit);

        // Pass localLinkage flag to mangleQualifiedName
        oss << mangleQualifiedName(context, *funcDecl, hasLocalLinkage);

        // Add parameter types. Function template instantiations include the
        // dependent return type in the function type encoding.
        oss << mangleSignatureWithConcreteFallback(context, *funcDecl);

        // ROSE Extension: Add filename suffix for entities with internal linkage
        // Format: _R<mangled_filename>
        // This extends the Itanium ABI to provide unique names across translation units
        // Ownership was resolved from the original caller before choosing a
        // canonical declaration. Physical header locations do not identify a TU.
        if (hasLocalLinkage || inAnonNS)
            oss << mangleInternalLinkage(origDecl, true, translationUnit);

        result = oss.str();
    } else if (isSgNamespaceDeclarationStatement(decl)) {
        // Namespace declarations have no linker spelling.  They nevertheless
        // carry a distinct ExternalMangling identity (notably for reopening
        // and anonymous namespaces), so expose that through the ROSE domain.
        result = mangleRoseExternalDeclarationIdentity(*decl, "namespace", translationUnit);
    } else if (const SgClassDeclaration* classDecl = isSgClassDeclaration(decl)) {
        if (localFunctionScope(getScopeHierarchy(*classDecl->get_scope())))
        {
            ManglingContext context(translationUnit);
            return mangleType(context, classDecl->get_type(), true, false);
        }
        // A named class's type continues to use the normal Itanium type
        // encoding.  This declaration result represents the broader ROSE AST
        // identity, for which the ABI has no standalone symbol.
        const char* category = isSgTemplateInstantiationDecl(decl)
                                  ? "template_instantiation"
                                  : (isSgTemplateClassDeclaration(decl) ? "template_class" : "class");
        result = mangleRoseExternalDeclarationIdentity(*decl, category, translationUnit);
    } else if (isSgEnumDeclaration(decl)) {
        result = mangleRoseExternalDeclarationIdentity(*decl, "enum", translationUnit);
    } else if (isSgTypedefDeclaration(decl)) {
        result = mangleRoseExternalDeclarationIdentity(*decl, "typedef", translationUnit);
    } else if (isSgTemplateInstantiationDirectiveStatement(decl)) {
        result = mangleRoseExternalDeclarationIdentity(*decl, "template_instantiation_directive", translationUnit);
    } else {
        throw UnsupportedItaniumConstruct("Unsupported declaration type for mangling");
    }

    return result;
}

std::string
mangleTypeName(const SgType& n, bool withReturnType, bool withArrayToPointerDecay,
               const SgSourceFile* translationUnit)
{
    ManglingContext context(translationUnit);
    return mangleType(context, &n, withReturnType, withArrayToPointerDecay);
}

} // anonymous namespace

// Declaration mangling - cache wrapper.
const std::string&
itaniumName(const SgDeclarationStatement& n, bool withUniqueMain)
{
    const auto translationUnit = inferTranslationUnit(n);
    return cachedItaniumName(n, withUniqueMain ? 1 : 0, translationUnit,
                             [&]() { return mangleDeclaration(n, withUniqueMain, translationUnit); });
}

// Declaration mangling - pointer version (delegates to reference version)
const std::string&
itaniumName(const SgDeclarationStatement* n, bool withUniqueMain)
{
    if (!n)
        throw std::runtime_error("Cannot mangle null declaration");

    return itaniumName(*n, withUniqueMain);
}

// Type mangling - cache wrapper.
const std::string&
itaniumName(const SgType& n, bool withReturnType, bool withArrayToPointerDecay)
{
    const int flags = (withReturnType ? 1 : 0) | (withArrayToPointerDecay ? 2 : 0);
    const auto translationUnit = inferTranslationUnit(n);
    return cachedItaniumName(n, flags, translationUnit,
                             [&]() { return mangleTypeName(n, withReturnType, withArrayToPointerDecay, translationUnit); });
}

// Type mangling - pointer version (delegates to reference version)
const std::string&
itaniumName(const SgType* n, bool withReturnType, bool withArrayToPointerDecay)
{
    if (!n)
        throw std::runtime_error("Cannot mangle null type");

    return itaniumName(*n, withReturnType, withArrayToPointerDecay);
}

namespace
{

std::string
mangleInitializedName(const SgInitializedName& n, const SgSourceFile* translationUnit)
{
    if (isSgCtorInitializerList(n.get_parent()))
        throw std::runtime_error("Cannot mangle constructor-initializer target");

    ManglingContext context(translationUnit);

    std::string name = n.get_name().getString();
    sg::NotNull<const SgScopeStatement> scope = n.get_scope();

    // Function parameters and non-static data members are not emitted as
    // independent ABI symbols.  ROSE still needs stable, unique identities
    // for cross-translation-unit analysis, so encode them in its reserved
    // extension namespace before applying ordinary C/C++ linkage handling.
    if (const SgFunctionDeclaration* function = findEnclosingFunctionDeclaration(n))
    {
        if (SgFunctionParameterList* parameters = function->get_parameterList())
        {
            const SgInitializedNamePtrList& names = parameters->get_args();
            if (std::find(names.begin(), names.end(), &n) != names.end())
                return mangleRoseParameterIdentity(n, *function, translationUnit);
        }
    }

    if (/*const SgClassDefinition* classDefinition =*/ isSgClassDefinition(scope))
        // Fields have no independent ABI symbol, but their class-qualified
        // spelling is stable across the syntax-oriented member declarations
        // that ROSE can create (including static-member definitions).
        return std::string(ABI_PREFIX) + mangleNestedName(context, *scope, name) +
               (isInAnonymousNamespace(scope) ? mangleInternalLinkage(&n, true, translationUnit) : "");

    // Condition 2: Check for C linkage (extern "C") - variables
    // NOTE: ROSE doesn't propagate extern "C" linkage to SgVariableDeclaration
    // the same way it does for SgFunctionDeclaration. This is a known limitation.
    // Variables declared with extern "C" will be mangled as C++ variables.

    // Check if this is a local variable or parameter. ROSE commonly gives
    // block-scope variables an SgBasicBlock scope, so walk parents instead of
    // relying only on n.get_scope().
    // Local variable or parameter - these typically aren't mangled
    // but we'll mangle them with the function scope
    // Local variables and parameters have no ABI linker spelling.  Use
    // the long ExternalMangling identity as the ROSE extension payload:
    // this is the one canonical identity that survives both source and
    // compiler-generated template AST forms.  The fallback keeps the
    // historical owner-based spelling for nodes ExternalMangling rejects.
    if (findEnclosingFunctionDeclaration(n))
        return ( std::string(ABI_PREFIX)
               + ITANIUM_ROSE_EXT
               + "local_external_"
               + roseIdentityToken(mangleExternalIdentity(&n, translationUnit))
               );

    // Condition 1: Check for C language source file
    if (SageInterface::is_C_language()) {
        const auto variable = isSgVariableDeclaration(n.get_parent());
        return name + (isStaticVariable(variable) ? mangleInternalLinkage(&n, true, translationUnit) : "");
    }

    // TODO(itanium-review): a non-static variable at global scope has no mangling in the ABI: its
    //   symbol is the plain identifier x, and only namespace/class members are _ZN..E.  A static
    //   one is _ZL1x.  This emits _Z1x for the common case.  Variables are not covered by the
    //   nm-based function reference; add a name-level test.
    //   ABI:  General (#mangling-general), Names (#mangle.name)
    // Global or namespace-scope variable
    std::ostringstream oss;

    oss << ABI_PREFIX;

    // Check if this is a static variable (internal linkage)
    // Get the parent variable declaration to check storage modifier
    const SgVariableDeclaration* varDecl = isSgVariableDeclaration(n.get_parent());
    bool const hasStaticStorage = isStaticVariable(varDecl);
    bool const inAnonNS         = isInAnonymousNamespace(scope);
    bool const hasLocalLinkage  = hasLocalLinkageMarker(hasStaticStorage, inAnonNS);

    // Determine if this is at global scope
    bool const isGlobalScope = (isSgGlobal(scope) != nullptr);

    // For global static variables: add 'L' right after _Z
    // For namespaced static variables: 'L' will be added inside nested name
    if (hasLocalLinkage && isGlobalScope)
        oss << ABI_LOCAL_LINKAGE;

    oss << mangleNestedName(context, *scope, name, "", hasLocalLinkage);

    // ROSE Extension: Add filename suffix for static variables to disambiguate across files
    // Format: _R<mangled_filename>
    // This extends the Itanium ABI to provide unique names for static symbols
    if ((hasLocalLinkage || inAnonNS) && varDecl)
        oss << mangleInternalLinkage(varDecl, true, translationUnit);

    return oss.str();
}

} // anonymous namespace

// Initialized-name mangling - cache wrapper.
const std::string&
itaniumName(const SgInitializedName& n)
{
    const auto translationUnit = inferTranslationUnit(n);
    return cachedItaniumName(n, 0, translationUnit, [&]() { return mangleInitializedName(n, translationUnit); });
}

// InitializedName mangling - pointer version (delegates to reference version)
const std::string&
itaniumName(const SgInitializedName* n)
{
    if (!n)
        throw std::runtime_error("Cannot mangle null initialized name");

    return itaniumName(*n);
}

const std::string&
itaniumName(const SgDeclarationStatement& n, const SgSourceFile& translationUnit, bool withUniqueMain)
{
    return cachedItaniumName(n, withUniqueMain ? 1 : 0, &translationUnit,
                            [&]() { return mangleDeclaration(n, withUniqueMain, &translationUnit); });
}

const std::string&
itaniumName(const SgDeclarationStatement* n, const SgSourceFile& translationUnit, bool withUniqueMain)
{
    if (!n)
        throw std::runtime_error("Cannot mangle a null node");
    return itaniumName(*n, translationUnit, withUniqueMain);
}

const std::string&
itaniumName(const SgType& n, const SgSourceFile& translationUnit, bool withReturnType, bool withArrayToPointerDecay)
{
    return cachedItaniumName(n, (withReturnType ? 1 : 0) | (withArrayToPointerDecay ? 2 : 0), &translationUnit,
                            [&]() { return mangleTypeName(n, withReturnType, withArrayToPointerDecay, &translationUnit); });
}

const std::string&
itaniumName(const SgType* n, const SgSourceFile& translationUnit, bool withReturnType, bool withArrayToPointerDecay)
{
    if (!n)
        throw std::runtime_error("Cannot mangle a null node");
    return itaniumName(*n, translationUnit, withReturnType, withArrayToPointerDecay);
}

const std::string&
itaniumName(const SgInitializedName& n, const SgSourceFile& translationUnit)
{
    return cachedItaniumName(n, 0, &translationUnit,
                            [&]() { return mangleInitializedName(n, &translationUnit); });
}

const std::string&
itaniumName(const SgInitializedName* n, const SgSourceFile& translationUnit)
{
    if (!n)
        throw std::runtime_error("Cannot mangle a null node");
    return itaniumName(*n, translationUnit);
}

void
clearItaniumNameCache()
{
    mangleCache.clear();
    concreteFallbackWarnings.clear();
}

std::string
itaniumLocalLinkageSuffix(boost::string_view filename)
{
    return std::string(ITANIUM_ROSE_EXT) + mangleFilename(filename);
}

} // namespace Rose::Source::Analysis
