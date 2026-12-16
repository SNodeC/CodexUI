# Repository-owned package builds

CodexUI requires AISuite 3.0.0 or a later 3.x release and SNode.C 6.0.0 or a later 6.x release. The major versions requested by CMake match the dependency ranges in `packages.json`.

The chain checks out tagged source and submodules into `SOURCE_DIR` and independent CI assets into `CI_DIR`. The native hook selects `$CI_DIR/package/config.cmake`, shared with local CPack. It records exact dependency versions/revisions from `DEPENDENCIES_JSON` and preserves the existing Sonnet plugin dependency. Core-ci checks the declaration's compatibility ranges while planning. No product source is changed.
