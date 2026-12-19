import { useEffect, useState } from 'preact/hooks';

// The tablet arrangement of the touch layout: a landscape window wide enough for two panes. Only the window's shape
// decides, so a tablet switches as it turns and every host gets the same; phones stay portrait and never match. The
// root carries data-wide while it holds (phone/tablet.css).
const query = '(min-width: 900px) and (orientation: landscape)';
let media: MediaQueryList | null = null;                // made by initWide: modules load before a page exists in tests
const apply = () => { document.documentElement.toggleAttribute('data-wide', !!media?.matches); };

export function initWide() { media = matchMedia(query); media.addEventListener('change', apply); apply(); }
export function useWide(): boolean {
  const [wide, setWide] = useState(!!media?.matches);
  useEffect(() => {
    const changed = () => setWide(!!media?.matches);
    media?.addEventListener('change', changed); changed();
    return () => media?.removeEventListener('change', changed);
  }, []);
  return wide;
}
