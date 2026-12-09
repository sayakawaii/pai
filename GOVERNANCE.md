# Governance

PAI is an open interface between PON chips and the software that manages
OLTs. Its value depends on chip vendors, OLT vendors and operators trusting
that no single party controls it. This document says who decides what, and
how.

## Principles

- **Neutrality.** The ABI is defined from public standards (ITU-T, BBF, ONF,
  SAI). No contribution is accepted because of who proposes it, and none is
  rejected because it helps a competitor.
- **Stability.** Once 1.0 is released, the driver ABI changes only as the
  [ABI policy](docs/abi-policy.md) allows: additions within a major
  version, nothing removed or renumbered.
- **Openness.** Decisions are made in public: issues, pull requests and
  their discussions.

## Roles

**Contributors** are anyone who opens an issue or pull request.

**Maintainers** review and merge pull requests, triage issues, cut releases
and enforce the [code of conduct](CODE_OF_CONDUCT.md). They are listed in
[MAINTAINERS.md](MAINTAINERS.md), each with the areas they look after. A
contributor with a record of substantial, sustained contributions can be
nominated by a maintainer and becomes a maintainer when no other maintainer
objects within two weeks. A maintainer inactive for six months moves to the
emeritus list.

## Decisions

Most changes are decided by lazy consensus: a pull request approved by one
maintainer, with no open objection from another, can be merged.

These need more:

| Change | Requires |
| --- | --- |
| Driver ABI or northbound C API (`pai_drv.h`, `pai.h`, metadata) | two maintainer approvals, preferably from different organisations, and one week open for comment |
| A new conformance tier, or a change to what an existing tier requires | the same |
| Major version (breaking ABI change), governance or license changes | two thirds of the maintainers in favour |

An objection must come with a reason and, where possible, an alternative.
When consensus is not reached, maintainers vote; a simple majority decides,
except where the table says otherwise.

## Organisational balance

As soon as maintainers from three organisations take part, no single
organisation may hold more than half of the maintainer seats; when it does,
its maintainers abstain from votes until the balance is restored.

## Conformance claims

A driver may be described as "PAI conformant" for an API version and a set
of tiers when its published `pai-conformance` report shows PASS for those
tiers ([certification](docs/certification.md)). Maintainers may remove a
listed claim that cannot be reproduced.

## Future home

The project intends to move to a vendor-neutral foundation once several
chip vendors take part. The maintainers decide that move under the
two-thirds rule above.
