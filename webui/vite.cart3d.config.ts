import { defineConfig } from 'vite';
import { targetPlatform, webuiOutDir } from './scripts/platform.mjs';

// The 3D cartridge (three.js, Draco decoder, model) ships as its own IIFE next to gui.js; gui.js adds it only when
// the cartridge setting is "3d", so the CSS cartridge never pays for it. Assets are inlined (lib mode).
export default defineConfig({
  assetsInclude: ['**/*.glb'],
  build: {
    ...(targetPlatform === 'iOS' ? { target: 'safari14' } : {}),
    outDir: webuiOutDir('gui'), emptyOutDir: false,
    lib: { entry: 'apps/gui/cartridge/cart3d/index.ts', name: 'OGPlayCart3D', formats: ['iife'], fileName: () => 'cart3d.js' },
  },
});
