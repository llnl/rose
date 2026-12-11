#include <sage3basic.h>
#include <Rose/Source/Analysis/ManglingTranslationUnit.h>

#include <string>

#include <sageGeneric.h>

namespace rsa = Rose::Source::Analysis;

namespace
{
  // Declaration links are inspected directly, without traversing chains.
  // If a program gets stuck in an endless loop in an ownership/type walk,
  // cycle detection could be considered after identifying the offending links.
  bool
  declarationHasStaticStorage(const SgFunctionDeclaration* declaration)
  {
    if (!declaration || isSgMemberFunctionDeclaration(declaration))
      return false;

    const auto hasStatic = [](const SgFunctionDeclaration* function)
                          {
                            return function && function->get_declarationModifier().get_storageModifier().isStatic();
                          };

    if (hasStatic(declaration))
      return true;

    const auto defining = isSgFunctionDeclaration(declaration->get_definingDeclaration());
    if (defining != declaration && hasStatic(defining))
      return true;

    const auto first = isSgFunctionDeclaration(declaration->get_firstNondefiningDeclaration());
    return first != declaration && hasStatic(first);
  }

  const SgSourceFile*
  parentTranslationUnit(const SgNode* node)
  {
    return sg::ancestor<SgSourceFile>(node);
  }

  const SgSourceFile*
  declarationTranslationUnit(const SgDeclarationStatement* declaration)
  {
    if (!declaration)
      return nullptr;

    if (const auto file = parentTranslationUnit(declaration))
      return file;

    return parentTranslationUnit(declaration->get_scope());
  }

  const SgSourceFile*
  linkedTranslationUnit(const SgDeclarationStatement& declaration,
                        const SgDeclarationStatement* pattern = nullptr)
  {
    if (const auto file = parentTranslationUnit(declaration.get_scope()))
      return file;

    // Defining/nondefining links may point back to this declaration.
    // Check each linked declaration once; do not follow its links again.
    const auto defining = declaration.get_definingDeclaration();
    const auto first = declaration.get_firstNondefiningDeclaration();
    const auto definingFile = defining != &declaration ? declarationTranslationUnit(defining) : nullptr;
    const auto firstFile = first != &declaration ? declarationTranslationUnit(first) : nullptr;
    const auto patternFile = declarationTranslationUnit(pattern);

    if (  (definingFile && firstFile   && definingFile != firstFile)
       || (definingFile && patternFile && definingFile != patternFile)
       || (firstFile    && patternFile && firstFile    != patternFile)
       )
      return nullptr; // Conflicting ownership needs explicit context.

    return definingFile ? definingFile : (firstFile ? firstFile : patternFile);
  }

  const SgSourceFile*
  optionalTranslationUnit(const SgNode* node)
  {
    return node ? rsa::inferTranslationUnit(*node) : nullptr;
  }

  struct TranslationUnitFinder : sg::DispatchHandler<const SgSourceFile*>
  {
      void handle(const SgNode&) {}

      void handle(const SgDeclarationStatement& declaration)
      {
        res = linkedTranslationUnit(declaration);
      }

      void handle(const SgTemplateInstantiationFunctionDecl& declaration)
      {
        res = linkedTranslationUnit(declaration, declaration.get_templateDeclaration());
      }

      void handle(const SgTemplateInstantiationMemberFunctionDecl& declaration)
      {
        res = linkedTranslationUnit(declaration, declaration.get_templateDeclaration());
      }

      void handle(const SgInitializedName& name)
      {
        res = parentTranslationUnit(name.get_scope());
      }

      void handle(const SgClassType& type)
      {
        res = optionalTranslationUnit(type.get_declaration());
      }

      void handle(const SgEnumType& type)
      {
        res = optionalTranslationUnit(type.get_declaration());
      }

      template<class Type>
      void handleBaseType(const Type& type)
      {
        res = optionalTranslationUnit(type.get_base_type());
      }

      void handle(const SgTypedefType& type)         { handleBaseType(type); }
      void handle(const SgModifierType& type)        { handleBaseType(type); }
      void handle(const SgPointerType& type)         { handleBaseType(type); }
      void handle(const SgReferenceType& type)       { handleBaseType(type); }
      void handle(const SgRvalueReferenceType& type) { handleBaseType(type); }
      void handle(const SgArrayType& type)           { handleBaseType(type); }
      void handle(const SgDeclType& type)            { handleBaseType(type); }

      void handle(const SgFunctionType& type)
      {
        const SgSourceFile* file = optionalTranslationUnit(type.get_return_type());
        for (const auto parameter: type.get_arguments())
        {
          const auto owner = optionalTranslationUnit(parameter);
          if (file && owner && file != owner)
          {
            res = nullptr;
            return;
          }

          if (owner)
            file = owner;
        }

        res = file;
      }
  };
}

namespace Rose::Source::Analysis
{
  bool
  functionHasStaticLinkage(const SgFunctionDeclaration& declaration)
  {
    if (declarationHasStaticStorage(&declaration))
      return true;

    // EDG instantiations need not copy the template pattern's storage flag.
    if (const auto instantiation = isSgTemplateInstantiationFunctionDecl(&declaration))
      return declarationHasStaticStorage(instantiation->get_templateDeclaration());

    return false;
  }

  const SgSourceFile*
  inferTranslationUnit(const SgNode& node)
  {
    // Preserve the original node's ownership before following declaration
    // links: canonical declarations can be shared across input files.
    if (const auto file = parentTranslationUnit(&node))
      return file;

    return sg::dispatch(TranslationUnitFinder{}, &node);
  }

  std::string
  translationUnitFilename(const SgSourceFile* file)
  {
    if (!file)
      return {};

    const std::string filename = file->get_sourceFileNameWithPath();
    if (filename.empty() || filename == "NULL_FILE" || filename == "compilerGenerated")
      return {};

    return filename;
  }
}
