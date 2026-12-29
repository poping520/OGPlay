import { useEffect, useMemo, useState } from 'preact/hooks';
import { rpc } from '../shared/rpc';
import { t } from '../shared/i18n';
import { CENTRED, reflow } from './license-text';
import { NavList, NavRow, Paths } from './settings-ui';

// Open-source acknowledgements: the host lists the projects shipped with OGPlay (data/credits, written by
// tools/credits.py) and reads a project's license texts only when its page is opened. Projects OGPlay uses itself
// are listed; the ones it only gets through them are on their parent's page. The About page shows one row, which
// opens the list, which opens a project (settings-page.tsx keeps the open pages).
export interface CreditProject { id: string; name: string; version: string; url: string; original_url?: string; license: string | null; parent?: string }
export interface CreditNode { project: CreditProject; children: CreditNode[] }
interface CreditNotices { id: string; notices: { title: string; text: string }[] }
export type OpenCredit = (node: CreditNode) => void;

export function creditTree(projects: CreditProject[]): CreditNode[] {
  const nodes = new Map(projects.map(project => [project.id, { project, children: [] as CreditNode[] }]));
  const roots: CreditNode[] = [];
  for (const node of nodes.values()) (nodes.get(node.project.parent ?? '')?.children ?? roots).push(node);
  return roots;
}

function dependencyCount(node: CreditNode): number {
  return node.children.reduce((total, child) => total + 1 + dependencyCount(child), 0);
}

export function creditSummary(node: CreditNode): string {
  const count = dependencyCount(node);
  return [node.project.license ?? t('settings.credits.severalLicenses'),
    count ? t('settings.credits.dependencyCount', { n: count }) : ''].filter(Boolean).join(' · ');
}

// Both answers are fixed for the life of the launcher. Kept here, a page gone back to is complete at once and can
// take its scroll position again.
let tree: CreditNode[] | null = null;
const texts = new Map<string, CreditNotices['notices']>();
const message = (reason: unknown) => reason instanceof Error ? reason.message : String(reason);

function useCredits(): { nodes: CreditNode[] | null; error: string } {
  const [nodes, setNodes] = useState(tree);
  const [error, setError] = useState('');
  useEffect(() => {
    if (nodes) return;
    rpc<{ projects: CreditProject[] }>('about.credits').then(result => { tree = creditTree(result.projects); setNodes(tree); },
      reason => setError(message(reason)));
  }, []);
  return { nodes, error };
}

const Rows = ({ nodes, open }: { nodes: CreditNode[]; open: OpenCredit }) => <NavList>{nodes.map(node =>
  <NavRow key={node.project.id} title={node.project.name} note={creditSummary(node)} onClick={() => open(node)} />)}</NavList>;

export function CreditsRow({ onClick }: { onClick: () => void }) {
  const { nodes, error } = useCredits();
  return <NavRow icon="credits" title={t('settings.credits.title')}
    note={error || (nodes ? t('settings.credits.projectCount', { n: nodes.length }) : t('common.reading'))} onClick={onClick} />;
}

export function CreditList({ open }: { open: OpenCredit }) {
  const { nodes, error } = useCredits();
  return <>
    <p class="page-note">{t('settings.credits.intro')}</p>
    {nodes ? <Rows nodes={nodes} open={open} /> : <p class="page-note" role={error ? 'alert' : undefined}>{error || t('common.reading')}</p>}
  </>;
}

// Centred headings start at the edge.
function LicenseText({ text }: { text: string }) {
  const blocks = useMemo(() => reflow(text), [text]);
  return <div class="license-text">{blocks.map((block, index) =>
    <p key={index} class={`${block.kind} ${block.gap ? 'gap' : ''}`} style={block.indent && block.indent <= CENTRED ? { marginLeft: `${block.indent * .3}em` } : {}}>{block.text}</p>)}</div>;
}
// A project may come with a dozen texts of hundreds of lines: each is laid out once it is opened.
function FoldedLicense({ title, text }: { title: string; text: string }) {
  const [open, setOpen] = useState(false);
  return <details class="fact" onToggle={event => setOpen((event.currentTarget as HTMLDetailsElement).open)}>
    <summary data-nav>{title}</summary>{open && <LicenseText text={text} />}</details>;
}

export function CreditPage({ node: { project, children }, open }: { node: CreditNode; open: OpenCredit }) {
  const [notices, setNotices] = useState(texts.get(project.id) ?? null);
  const [error, setError] = useState('');
  useEffect(() => {
    if (notices) return;
    rpc<CreditNotices>('about.notices', { id: project.id }).then(result => { texts.set(project.id, result.notices); setNotices(result.notices); },
      reason => setError(message(reason)));
  }, []);
  const facts: [string, string][] = [];
  if (project.version) facts.push([t('common.version'), project.version]);
  facts.push([t('settings.credits.license'), project.license ?? t('settings.credits.severalLicenses')]);
  if (project.original_url) facts.push([t('settings.credits.currentRepo'), project.url], [t('settings.credits.originalRepo'), project.original_url]);
  else facts.push([t('settings.credits.repository'), project.url]);
  return <>
    <Paths rows={facts} />
    {children.length > 0 && <><h3 class="page-h">{t('settings.credits.dependencies')}</h3><Rows nodes={children} open={open} /></>}
    <h3 class="page-h">{t('settings.credits.license')}</h3>
    {!notices ? <p class="page-note" role={error ? 'alert' : undefined}>{error || t('common.reading')}</p>
      : notices.length === 1 ? <LicenseText text={notices[0].text} />
      : notices.map(notice => <FoldedLicense key={notice.title} title={notice.title} text={notice.text} />)}
  </>;
}
