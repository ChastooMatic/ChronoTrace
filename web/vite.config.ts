import { defineConfig, loadEnv } from 'vite';

// `npm run build` writes to web/dist, which is exactly what CMakeLists.txt
// (CT_WEB_DIST) watches and cmake/EmbedAssets.cmake embeds. Paths are absolute
// ("/assets/...") because EmbedAssets registers every file as "/<relative path>".
export default defineConfig(({ mode }) => {
  const env = loadEnv(mode, '.', '');
  const backend = env.CHRONOTRACE_BACKEND || '127.0.0.1:8080';
  return {
    base: '/',
    build: {
      outDir: 'dist',
      emptyOutDir: true,
      assetsDir: 'assets',
      sourcemap: false, // EmbedAssets skips *.map anyway
      target: 'es2022',
      cssCodeSplit: false,
      assetsInlineLimit: 1 << 20,
      chunkSizeWarningLimit: 1024,
      modulePreload: { polyfill: false },
    },
    server: {
      host: '127.0.0.1',
      port: 5173,
      proxy: {
        '/ws': { target: `ws://${backend}`, ws: true },
        '/export.ctrace': { target: `http://${backend}` },
        '/api': { target: `http://${backend}` },
      },
    },
  };
});
