# Itanium mangling: AST limitations

## Opaque predefined `__builtin_va_list`

The EDG-to-ROSE conversion in
`src/frontend/CxxFrontend/EDG/edgRose/convert_type.C` replaces the underlying
predefined `__builtin_va_list` type with an unnamed `SgTypeDefault`. EDG knows
the target-specific representation, but that information is lost from the
ROSE AST. For example, on x86_64 Linux GCC encodes a by-value `va_list`
parameter as a pointer to `__va_list_tag` after array-to-pointer adjustment;
ROSE retains only the opaque placeholder.

This affects predefined functions reachable through memory-pool traversal,
including `__builtin_vsprintf`, `__builtin_vsnprintf`, and the `__builtin_va_*`
family. Their declaration and full function-type mangling previously threw
`Unsupported type in Itanium mangling: SgTypeDefault`.

The mangler cannot recover a target-correct ABI encoding from this placeholder.
To preserve the analysis functionality of ExternalMangling, it now returns
`_Rdefault_type<name-length>_<name>` for `SgTypeDefault`. An unnamed placeholder
therefore has the stable identity `_Rdefault_type0_`. It emits an ERROR through
ROSE's diagnostics explaining the incomplete ABI encoding and the loss of
concrete `__builtin_va_list` information. The frontend and ROSE AST remain
unchanged. Distinct opaque types with the same stored name cannot be
distinguished, as with ExternalMangling; no invocation-specific identity is
introduced.

The `builtin_types` and `builtin_pool` regressions retain their real GCC
references. Only the `__builtin_vsprintf` wrapper with an actual unnamed
`SgTypeDefault` parameter is checked against the explicit ROSE extension
identity instead of GCC's unavailable target-specific type. A concrete AST
representation must still match the GCC golden name. The pool test checks
identity stability across cache clearing, and the source fixture checks the
ordinary ellipsis ABI encoding (`z`). Ellipsis handling itself is complete;
the limitation concerns `va_list` types, not repeated calls to variadic
functions.

Validation with the opaque fallback: all 88 registered ItaniumMangling and
ExternalMangling tests pass, including their equivalence checks. The updated
manglers were compiled as replacement shared libraries against installed ROSE
and loaded with `LD_PRELOAD`; the installation was not rebuilt. The pool test
reports ten selected built-ins and zero failures, and ROSE's ERROR diagnostic
for the opaque type was verified.

Complex types, signed/unsigned 128-bit integers, `__float128`, and resolved
`decltype`/`nullptr` types are separate mangler omissions and can be supported
using information already present in the AST.

Validation before the opaque fallback: compiled `ItaniumMangling.C` as a replacement
shared library against the installed ROSE and ran all 73 registered Itanium
regressions with that library preloaded. Seventy pass. The remaining three
(`builtin_types`, its GCC compiler-reference test, and `builtin_pool`) fail
only on the opaque `__builtin_va_list` representation. The pool test checks
ten selected built-ins and reports only the two `__builtin_vsprintf` API
failures. A full predefined-function pool audit leaves nine declaration and
nine function-type failures, all due to `SgTypeDefault`; the complex and
`__float128` failures are eliminated.

## Shared nondefining declarations across translation units

While testing static-linkage and unique-main location fallback, parsing two
files together revealed that this ROSE installation shares the first
nondefining declaration of `main` between the files. Its
`get_definingDeclaration()` link is overwritten to point at the second file's
definition. Explicit prototypes for identically named static functions can
also be shared between files, retaining the first file's location while the
defining link points at the second file.

For a shared nondefining node, the mangler cannot determine which definition
its caller intended. The AST is left unchanged. The generated-linkage tests
parse the two files independently and check that each canonical declaration
matches its own definition and that the resulting identities distinguish the
files. The mangler now falls back from a synthetic or missing location to the
linked defining declaration; template-pattern fallback remains available
when neither declaration supplies a usable source location.

The C++ generated-linkage fixture also contains a static definition inside an
`extern "C"` block. In this installed frontend, its defining and nondefining
function declarations have empty `get_linkage()` values, so the AST does not
retain the C language linkage. This AST issue is left unchanged; that fixture
checks declaration identity and source-file suffixes rather than asserting a
GCC linker spelling for this function.

Before the opaque-type fallback, the generated-location fallback was validated with the updated mangler
compiled against the installed ROSE: both new C/C++ regressions pass (12
synthetic nondefining declarations), and 72 of 75 registered Itanium tests
pass. The only remaining failures are the three existing opaque-`va_list`
regressions described above. With the opaque fallback those three tests pass;
the AST information loss remains documented rather than repaired.
