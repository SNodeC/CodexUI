import assert from "node:assert/strict";
import {readFile} from "node:fs/promises";
import {performance} from "node:perf_hooks";
import test from "node:test";

import {settingDraftFor, settingPresentation, turnSettingCatalog} from "../dist/index.js";

test("turn settings catalog projection scales linearly", () => {
    const source = count => ({
        models: Array.from({length: count}, (_, index) => ({
            model: `model-${index}`, displayName: `Model ${index}`,
            supportedReasoningEfforts: [{reasoningEffort: "low"}],
        })),
        permissionProfiles: Array.from({length: count}, (_, index) => ({
            id: `profile-${index}`, description: `Profile ${index}`,
        })),
    });
    const measure = raw => {
        const started = performance.now();
        const catalog = turnSettingCatalog(raw);
        const draft = settingDraftFor(new Map(), "catalog-scale", {}, catalog);
        const presentation = settingPresentation(draft, catalog);
        return {milliseconds: performance.now() - started, catalog, presentation};
    };
    const minimum = raw => {
        let result;
        for (let run = 0; run < 5; ++run) {
            const current = measure(raw);
            if (!result || current.milliseconds < result.milliseconds) {
                result = current;
            }
        }
        return result;
    };

    measure(source(64));
    const small = minimum(source(2_048));
    const large = minimum(source(8_192));
    assert.equal(small.presentation.models.length, 2_049);
    assert.equal(small.presentation.permissionProfiles.length, 2_049);
    assert.equal(large.presentation.models.length, 8_193);
    assert.equal(large.presentation.permissionProfiles.length, 8_193);
    assert(large.milliseconds <= small.milliseconds * 7 + 10,
        `settings catalog scaling exceeded its linear gate: ${small.milliseconds}/${large.milliseconds} ms`);
});

test("browser palette and brand are generated from the native presentation authority", async () => {
    const {generatedUiAssets} = await import("../tools/generate-ui-assets.mjs");
    const assets = generatedUiAssets();
    assert.equal(await readFile(new URL("../src/colors.css", import.meta.url), "utf8"), assets.colors);
    assert.equal(await readFile(new URL("../src/brand.svg", import.meta.url), "utf8"), assets.brand);
});
