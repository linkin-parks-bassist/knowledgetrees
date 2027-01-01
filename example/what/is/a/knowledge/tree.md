---
status: green
revised_at: "2027-01-01T16:40:57+00:00"
---

A knowledge tree is an authoritative, semantically structured knowledge substrate.
Directory choices progressively narrow natural-language questions; Markdown leaves
directly answer them. It is persistent memory and the primary agent retrieval
interface for its scope, not a catalog or link farm over human-oriented monoliths.

The tree is the materialized frontier of current knowledge. Every leaf is the best
direct answer now, advanced in lockstep with reality, implementation, requirements,
plans, and decisions. It is not an event store. Superseded claims and work chronology
belong in Git history; a past fact remains only when it answers a current question or
explains a present constraint.

Knowledge trees must hold knowledge at every scale. There is no minimum level of
abstraction or importance: very fine-grained implementation knowledge belongs in
the tree just as much as architecture, design decisions, plans, and specifications.
This includes what function `f` does and why, its inputs, outputs, ownership,
side effects and invariants; what file `z` contains; where typedef `y` is declared;
include order and dependency constraints; repository folders and their roles;
and information normally expressed in code comments. Establish these direct answers
in the owning project or subsystem tree. Do not omit them because they are small,
obvious, discoverable in source, or below the level of a design document.

Source code remains primary evidence for implemented behavior. A leaf contains the
checked answer and rationale, with source locations and review conditions for drift;
a filename or instruction to read the code alone does not establish the knowledge.
Existing comments need not be deleted to establish this coverage. The same tree
also holds broad architecture shape and cohesive specs; retrieval chooses the scale
needed by the question.

Context is working memory, not storage. Retrieve the smallest answer that resolves
the current question, then stop. Any directory can have a local root; nearest scope
filters irrelevant knowledge before semantic descent narrows the question. Broader
roots supply shared facts while local roots own refinements. Governing instructions
remain authoritative; knowledge of policy cannot silently weaken them.

![[what/determines/the/right/size/of/a/knowledge/leaf.md]]

The hard obligations are direct answers, incremental semantic retrieval, clear
canonical scope ownership, sentence-derived paths with hyphens rather than
underscores in multi-word components, immediate frontier reconciliation, truthful
provenance, portable project knowledge, and verified coverage before authorized
retirement of redundant sources. Documents and task bundles may be external
authorities, primary evidence, temporary ingestion sources, or presentations; they
are not competing internal knowledge stores.

See [[what/is/knowledge/leaf/metadata.md]] for verification states and expiry, and [[how/to/check/knowledgetree/proofs.md]] for proof coverage. Report a brown leaf immediately and stop unrelated work until reconciliation or explicit permission to ignore that specific incident.

The installed skill-shaped entry point is compatibility bootstrap into this
substrate, not a precedent for proliferating separately maintained skill documents.
