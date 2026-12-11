#ifndef ROSE_Source_Analysis_ManglingTranslationUnit_H
#define ROSE_Source_Analysis_ManglingTranslationUnit_H

#include <RoseFirst.h>
#include <string>

struct SgFunctionDeclaration;
struct SgNode;
struct SgSourceFile;

namespace Rose::Source::Analysis
{
  /** Tests whether a function has static storage specifying internal linkage.
   *
   *  Shared by ExternalMangling and ItaniumMangling. Checks the declaration and
   *  its directly linked defining and first nondefining declarations. For a
   *  function-template instantiation, also checks its template pattern and the
   *  pattern's directly linked declarations. Self-links are skipped; declaration
   *  chains are not traversed. The AST is not modified.
   *
   *  @param declaration Function declaration whose static linkage is queried.
   *  @return True if a checked declaration has the static storage modifier;
   *          false otherwise, including for member functions. Anonymous-namespace
   *          membership alone does not make this function return true. */
  bool functionHasStaticLinkage(const SgFunctionDeclaration& declaration);

  /** Infers the owning translation unit for a node used in name mangling.
   *
   *  Shared by ExternalMangling and ItaniumMangling. Searches the original
   *  node's parents before following scope, declaration, or type information.
   *  Declaration fallback checks directly linked definitions, first nondefining
   *  declarations, and template patterns, excluding self-links. Type fallback
   *  follows declarations or component types. Conflicting fallback owners yield
   *  a null result. The AST is not modified.
   *
   *  @param node Declaration, initialized name, or type whose ownership is sought.
   *              Source-file nodes themselves are not supported as inputs.
   *  @return A borrowed pointer to the owning SgSourceFile, or null if ownership
   *          cannot be inferred. For nodes shared across translation units, the
   *          result reflects the stored AST ownership; callers must supply
   *          explicit translation-unit context to select another instance. */
  const SgSourceFile* inferTranslationUnit(const SgNode& node);

  /** Retrieves a translation unit's primary input filename for linkage suffixes.
   *
   *  @param file Translation unit whose filename is requested; may be null.
   *  @return Its stored source filename with path, rather than a declaration's
   *          physical header location. Returns an empty string for a null file
   *          or an empty, NULL_FILE, or compilerGenerated filename. The path is
   *          returned without additional normalization or mangling. */
  std::string translationUnitFilename(const SgSourceFile* file);
}

#endif
