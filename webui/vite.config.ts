import { defineConfig } from 'vite';
import { phone, targetPlatform, webuiOutDir } from './scripts/platform.mjs';

// Classic IIFE avoids file:// ES module CORS restrictions in the system WebView.
export default defineConfig({
  // Windows, Linux and Android bundle SN Pro; macOS uses its system face. Android is the phone launcher: its
  // own entry, and shared code drops the console side (and desktop-only features) on __OGPLAY_PHONE__.
  define: {
    __OGPLAY_SN_PRO__: JSON.stringify(!['Darwin', 'iOS'].includes(targetPlatform)),
    __OGPLAY_PHONE__: JSON.stringify(phone),
  },
  build: {
    ...(targetPlatform === 'iOS' ? { target: 'safari14' } : {}),
    outDir: webuiOutDir('gui'), emptyOutDir: true,
    lib: { entry: phone ? 'apps/gui/phone/main.tsx' : 'apps/gui/main.tsx', name: 'OGPlayGui', formats: ['iife'], fileName: () => 'gui.js' },
    cssCodeSplit: false,
  },
});
