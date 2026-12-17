#ifndef LESH_SUBSTRATE_ABI_STATUS_H
#define LESH_SUBSTRATE_ABI_STATUS_H

/* The C ABI's status space (#93, ADR-0008), shared by every header on the
 * boundary: the editor's verbs (leshper/abi.h), the prompt's (ui/prompt/abi.h)
 * and the shell-state verbs (runtime/abi.h, #276). In the substrate because the
 * shell-state verbs are lesh_runtime's, which does not link the editor, and one
 * status space must not be defined twice.
 *
 * Macros only, so C includes it as readily as C++. */

#define LESH_OK 0

/* A malformed argument: a null pointer, an out-of-range enumerator, a name
 * that is not snake_case. */
#define LESH_ERR_INVAL (-1)

/* An out buffer too small for the answer. The length out-parameter is still
 * filled in with what would have been needed, so the caller can retry. */
#define LESH_ERR_TOOSMALL (-2)

/* The request this token belongs to has been superseded. Returned by the
 * cooperative poll, and the conventional status for a reactor that noticed and
 * gave up. */
#define LESH_ERR_SUPERSEDED (-3)

/* The action recursion ceiling (#92: 64) was reached. */
#define LESH_ERR_RECURSION (-4)

/* Structurally refused: shadowing an unshadowable original, a capability that
 * does not exist yet (selection writes until #96), an operation whose
 * combination is not meaningful (history movement with staged edits pending). */
#define LESH_ERR_REFUSED (-5)

/* No action or reactor of that name is registered. */
#define LESH_ERR_NOTFOUND (-6)

#endif
