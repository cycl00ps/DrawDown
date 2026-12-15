import { defineConfig } from 'vite';

export default defineConfig({
  root: '.',
  server: {
    port: 5173,
    proxy: {
      '/api': {
        target: process.env.DRAWDOWN_API_TARGET || 'http://localhost:3000',
        changeOrigin: true,
      },
    },
  },
});
