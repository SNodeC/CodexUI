import {defineConfig} from "vite";

export default defineConfig({
    base: "./",
    build: {
        outDir: "app-dist",
        rollupOptions: {
            output: {
                manualChunks: {
                    react: ["react", "react-dom"],
                    markdown: ["react-markdown", "remark-gfm"],
                },
            },
        },
    },
});
