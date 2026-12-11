#ifndef ROSE_Source_Analysis_ItaniumMangling_H
#define ROSE_Source_Analysis_ItaniumMangling_H 1

#include <RoseFirst.h>
#include <string>
#include <boost/utility/string_view.hpp>

struct SgSourceFile;

namespace Rose::Source::Analysis
{
  /// Experimental Itanium C++ ABI name mangling API.
  ///    https://itanium-cxx-abi.github.io/cxx-abi/abi.html
  ///
  /// Linkage support: supported external-linkage C++ entities use ABI
  /// encodings shared across translation units; C-linkage functions use plain
  /// names. Local (internal) linkage uses ABI markers and a ROSE filename
  /// suffix to distinguish translation units. Declarations with no linkage
  /// (e.g., function-local variables/classes and parameters) use ROSE analysis
  /// identities: local classes include lexical paths, parameters use indices,
  /// and local variables inherit ExternalMangling's block-scope collisions.
  ///
  /// For entities with an ABI-visible C++ symbol, this API aims to produce an
  /// Itanium-compatible spelling.  It is also a ROSE analysis API, however,
  /// and therefore gives stable names to AST entities for which the ABI does
  /// not define standalone linker symbols (for example, parameters, local
  /// entities, and declaration nodes).  Those ROSE-only identities use the
  /// reserved _R extension namespace, and internal-linkage entities may
  /// include primary translation-unit filenames so they remain distinct
  /// across the translation units in a ROSE project.
  /// Opaque SgTypeDefault types also use a ROSE extension identity and emit
  /// a warning diagnostic: their concrete ABI representation is unavailable
  /// (notably for __builtin_va_list in the EDG-to-ROSE conversion).
  ///
  /// A function-template specialization whose name and template arguments are
  /// supported can use a concrete-signature fallback when its dependent ABI
  /// signature is unsupported. The complete name/argument prefix is followed
  /// by \c _Rconcrete_signature_<length>_<function-type>, with an independent
  /// encoding of the concrete return type and adjusted parameters. An optional
  /// \c _Rtemplate_origin_<length>_<source-origin> distinguishes template origins;
  /// internal linkage still appends the primary translation-unit suffix.
  /// A warning is emitted once per pattern/reason until clearItaniumNameCache.
  /// Origin information is best effort: absent origins permit collisions, and
  /// equivalent templates seen at different source sites can produce different
  /// fallback identities. These names are ROSE analysis identities. Unsupported
  /// name/argument prefixes or concrete types continue to raise runtime errors.
  ///
  /// Function-local classes and their members/fields use
  /// \c _Z_Rlocal_<owner-length>_<full-owner-name>_<lexical-child-path>_N<relative-name>E.
  /// The owner retains template arguments, fallback extensions, and TU suffixes.
  /// Owned-child positions distinguish repeated names within a function, without
  /// using addresses or synthetic source locations. Local class declarations
  /// and standalone type queries share this identity. Equivalent header bodies
  /// agree across TUs; changes to their lexical structure can change these names.
  /// Local entities in main always use its TU-qualified owner identity so class,
  /// type, field, and member APIs agree regardless of the unique-main option.
  /// Missing lexical ownership information remains an unsupported error.
  ///
  /// Consequently, a returned name is not universally a linker name: callers
  /// that need a compiler or linker ABI spelling should use this API only for
  /// supported ABI-visible entities and avoid ROSE extension spellings.  This
  /// note describes the intended boundary, rather than an exhaustive list of
  /// differences from the Itanium C++ ABI.  The API is experimental and is
  /// not yet a replacement for ExternalMangling.

  /// Returns the Itanium local-linkage suffix for \p filename.
  std::string itaniumLocalLinkageSuffix(boost::string_view filename);

  /// Generates an Itanium-compatible or ROSE analysis identity for
  /// SgDeclarationStatements.
  /// \param  n              the SgDeclarationStatement for which the mangled name is generated.
  /// \param  withUniqueMain if true the main function is made unique (enables processing projects with
  ///                        multiple main functions).
  /// \return an ABI-compatible name where the ABI defines one; otherwise a
  ///         ROSE extension identity, including a warned concrete-signature
  ///         fallback for unsupported function-template signatures
  /// \throws a runtime error if a node is passed for which no direct name mangling exists.
  ///         examples include: SgFunctionParameterList, SgVariableDeclaration
  /// \details
  ///    Function-template specializations retain their template arguments and
  ///    template-pattern signature, including structured dependent member types
  ///    and supported dependent decltype call expressions.
  ///    This preserves the template identity even when distinct specializations
  ///    have the same concrete return and parameter types. Unsupported patterns
  ///    can use the documented concrete-signature extension above.
  ///    Otherwise, the mangled name resolves types to their respective
  ///    canonical representation following the Itanium naming standard.
  ///    e.g., the two foo's below have the same mangled name when they are declared in
  ///          different translation units. The standard ROSE name mangling generates
  ///          different mangled names due to the presence of a typedef/using declaration.
  /// \code
  /// // unit1.cc
  /// using XInt = int;
  /// void foo(XInt);
  /// // unit2.cc
  /// void foo(int);
  /// \endcode
  /// \{
  const std::string&
  itaniumName(const SgDeclarationStatement& n, bool withUniqueMain = false);

  const std::string&
  itaniumName(const SgDeclarationStatement* n, bool withUniqueMain = false);
  /// \}

  /// Generates an Itanium-compatible type encoding for SgType nodes.
  /// \param  n              the SgType for which the mangled name is generated.
  /// \param  withReturnType if true, the return type of a function type is included in the mangled name.
  /// \param  withArrayToPointerDecay if true arrays are mangled as pointers
  /// \return a mangled name
  /// \details
  ///    withReturnType and withArrayToPointerDecay provide context for the name mangling.
  ///    e.g.,
  ///    * to mangle the type of f in int f (float nums[]); would require
  ///      withReturnType = false (return type not relevant)
  ///      withArrayToPointerDecay = true (nums will be mangled as pointer)
  ///    * to mangle the type of sum in int f (float (*sum)(float nums[])); would require
  ///      withReturnType = true (return type is relevant)
  ///      withArrayToPointerDecay = true (nums will be mangled as pointer)
  /// \{
  const std::string&
  itaniumName(const SgType& n, bool withReturnType=true, bool withArrayToPointerDecay=false);

  const std::string&
  itaniumName(const SgType* n, bool withReturnType=true, bool withArrayToPointerDecay=false);
  /// \}

  /// Generates an Itanium-compatible or ROSE analysis identity for
  /// SgInitializedName nodes.  Parameters use ROSE's reserved _R extension
  /// namespace so they remain stable, distinct analysis identities.  Data
  /// members use their class-qualified spelling.  Neither category has a
  /// standalone linker-symbol spelling in the Itanium ABI.
  /// \param  n              the initialized name for which the mangled name is generated.
  /// \return an ABI-compatible name where the ABI defines one; otherwise a
  ///         ROSE extension identity
  /// \{
  const std::string&
  itaniumName(const SgInitializedName& n);

  const std::string&
  itaniumName(const SgInitializedName* n);
  /// \}

  /// Explicit translation-unit context for internal-linkage identities.
  /// The suffix uses the primary input filename, not a physical header location.
  /// Existing overloads infer ownership from the original AST node; supply this
  /// context for shared canonical nodes or nodes whose ownership is unavailable.
  /// Translation-unit context propagates through enclosing scopes and types and
  /// participates in cache keys. Externally linked identities are unaffected.
  const std::string&
  itaniumName(const SgDeclarationStatement& n, const SgSourceFile& translationUnit, bool withUniqueMain = false);

  const std::string&
  itaniumName(const SgDeclarationStatement* n, const SgSourceFile& translationUnit, bool withUniqueMain = false);

  const std::string&
  itaniumName(const SgType& n, const SgSourceFile& translationUnit, bool withReturnType = true, bool withArrayToPointerDecay = false);

  const std::string&
  itaniumName(const SgType* n, const SgSourceFile& translationUnit, bool withReturnType = true, bool withArrayToPointerDecay = false);

  const std::string&
  itaniumName(const SgInitializedName& n, const SgSourceFile& translationUnit);

  const std::string&
  itaniumName(const SgInitializedName* n, const SgSourceFile& translationUnit);

  /// Clears the cache used by itaniumName.
  ///
  /// This invalidates all string references previously returned by itaniumName.
  void clearItaniumNameCache();
}

#endif /* ROSE_Source_Analysis_ItaniumMangling_H */
