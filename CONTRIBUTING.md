# Contributing to Arsenal Image Mounter

Read [README.md](README.md), [ARCHITECTURE.md](ARCHITECTURE.md) and [BUILD.md](BUILD.md). AI-assisted contributions must also follow [AGENTS.md](AGENTS.md); contributors are responsible for understanding and verifying their submissions.

## Licensing and contributor agreement

The source and APIs have the licensing arrangements described in [README.md](README.md) and [LICENSE.md](LICENSE.md), including AGPL v3 and alternative commercial licensing. **Contributors must sign the Arsenal Contributor Agreement (ACA)**, as already stated in the README. Contact [Arsenal Recon](https://ArsenalRecon.com/contact/) for the agreement or licensing questions. Do not submit code or test data that you lack rights to contribute; retain applicable third-party notices.

## Issues and changes

Provide affected version, Windows version/architecture, relevant backing mode, reproduction, expected/actual behavior and sanitized logs where appropriate. Use synthetic or disposable test images, not confidential forensic evidence. Discuss substantial driver/API or architectural changes before implementation.

Keep pull requests focused and explain effects on native and managed interfaces, compatibility, ownership and storage behavior. Identify authoritative WDK or protocol requirements where applicable. Include regression tests and distinguish compile checks from actual driver/runtime qualification, including untested configurations. No change to release, signing or licensing policies is implied by contributing. Maintainers decide acceptance, merging and publication.

## Scope and responsibility

This repository is for the public source components of Arsenal Image Mounter. Not every feature or binary of the commercial product is implemented here.

Ordinary virtual disks use the Windows storage, file-system, volume-management, encryption and related OS components. Identify which component owns the behavior before assigning responsibility. Defects in external image libraries, OS components, antivirus products or other third-party software should be investigated and directed to the appropriate maintainers or vendors where applicable. Interoperability issues and possible defects at component boundaries remain appropriate here.

For suspected antivirus false positives, contact the antivirus vendor through its false-positive reporting or customer support channel; AIM maintainers can provide technical clarification where appropriate. Identify the exact artifact, version, provenance and detection before drawing conclusions. A detection alone does not establish either a defect in AIM or a false positive. Legitimate source, dependency, build-integrity and reproducibility findings are welcome when supported and scoped. Questions about commercial licensing, closed-source features, company policy and distribution decisions should be directed to [Arsenal Recon](https://ArsenalRecon.com/contact/). Do not make commitments on behalf of the company or unrelated vendors.

## Technical reports and AI-assisted contributions

AI-assisted investigation and contributions are welcome. Contributors are responsible for understanding and verifying their claims, including citations, examples and proposed changes. Separate observed behavior, confirmed source defects, suspected mechanisms, untested hypotheses, design trade-offs and suggested remedies.

For each substantive finding, provide the following information where applicable (state unknowns instead of guessing):

| Item | Required information |
| --- | --- |
| Claim and classification | Specific affected behavior; defect, hypothesis, optimization, limitation or trade-off. |
| Source and binary identity | Commit, file/function/lines, and relevant installed component versions. |
| Execution path | Actual configuration and callers, callees, protected state, ownership and existing safeguards. |
| Requirement | Violated API/OS contract, standard, or correctness invariant; cite applicable revision and section when possible. |
| Scope | OS build/edition, architecture, mount mode, provider and backing storage. |
| Evidence | Observed symptom, reproduction, static reasoning, trace, test or measured benchmark; distinguish each. |
| Remedy | Proposed change, risks, preserved guarantees and affected sibling paths. |
| Validation | How to confirm or disprove the mechanism and demonstrate correctness of the remedy. |

Do not treat multiple AI outputs as independent proof. Do not present predicted consequences as observed failures, a successful build as runtime evidence, or a proposed remedy as safe without its own assessment. Negative tests must specify their coverage and limitations. Prefer realistic reproduction workloads, component-isolation experiments changing one variable at a time, and version-matched comparisons using disposable images. A hypothesis can still be useful when clearly labeled.

Keep code and tests consistent with [.editorconfig](.editorconfig), established API and documentation conventions, and compiler/analyzer requirements, including nullability. Avoid new warnings and unrelated cleanup. For protocol or storage behavior changes, include regression tests for relevant success, failure, boundary and lifecycle cases, plus a rationale for any differences between equivalent paths.

Read the [historical design rationale](docs/DESIGN-RATIONALE.md) before proposing changes that revisit established design or support decisions.
