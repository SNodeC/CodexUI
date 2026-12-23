# Repository-owned package builds

CodexUI requires AISuite 4.0.0 or a later 4.x release and SNode.C 7.0.0 or a later 7.x release. The major versions requested by CMake match the dependency ranges in `packages.json`.

The chain checks out tagged source and submodules into `SOURCE_DIR` and independent CI assets into `CI_DIR`. The native hook selects `$CI_DIR/package/config.cmake`, shared with local CPack. It records exact dependency versions/revisions from `DEPENDENCIES_JSON` and preserves the existing Sonnet plugin dependency. Core-ci checks the declaration's compatibility ranges while planning. No product source is changed.

DEB and RPM jobs skip tests with the CTest `performance` label. Run these benchmarks locally with `xvfb-run -a ctest --test-dir "$build" -L performance --output-on-failure` in a test-enabled build. Leave `CODEXUI_TIMING_POLICY` unset for strict timing checks. Functional tests stay in CI and report elapsed-time overruns as warnings.
