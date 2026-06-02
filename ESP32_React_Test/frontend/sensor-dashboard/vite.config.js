import { defineConfig } from 'vite'
import preact from '@preact/preset-vite'

export default defineConfig({
  plugins: [preact()],
  server: {
    proxy: {
      '/api': {
        target: 'http://192.168.4.1',  // Change to your ESP32 IP
        changeOrigin: true,
      }
    }
  }
})
