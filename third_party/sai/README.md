# SAI headers

Unmodified copies of `inc/` and `experimental/` from
[opencomputeproject/SAI](https://github.com/opencomputeproject/SAI) v1.19.2
(commit 5664fda1e55bc7d3ce95505c04b59e32f6d8c3a1), Apache License 2.0 (see
`LICENSE`).

Used only by the host path's switch backend (`hostpath/src/sai_backend.cpp`),
which loads a SAI implementation at run time; nothing links against a SAI
library at build time. To update, copy the same directories from a newer tag
and rebuild; nothing here is edited by hand.
