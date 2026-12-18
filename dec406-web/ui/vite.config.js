import { defineConfig } from 'vite'
import { svelte } from '@sveltejs/vite-plugin-svelte'

// npm run dev serves the UI on :5173 and forwards /api to a running dec406-web.
export default defineConfig({
  plugins: [svelte()],
  base: './',
  build: { outDir: 'dist', emptyOutDir: true },
  server: { proxy: { '/api': 'http://127.0.0.1:8406' } },
})
