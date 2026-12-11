import { useState, useEffect, useCallback, useRef } from 'react';
import { motion, AnimatePresence } from 'motion/react';
import { useConnection } from '../hooks/useConnection';
import { useDma } from '../hooks/useDma';
import { orpheus } from '../api/client';

interface LayoutProps {
  activePanel: string;
  onNavigate: (panel: string, address?: string) => void;
  dark: boolean;
  onToggleTheme: () => void;
  children: React.ReactNode;
}

interface NavItem {
  id: string;
  label: string;
  icon: string;
}

interface NavCategory {
  label: string;
  items: NavItem[];
  defaultOpen?: boolean;
}

const categories: NavCategory[] = [
  {
    label: 'Core',
    defaultOpen: true,
    items: [
      { id: 'processes', label: 'Processes', icon: '\u25A3' },
      { id: 'modules', label: 'Modules', icon: '\u29C9' },
      { id: 'memory', label: 'Memory', icon: '\u2B1A' },
      { id: 'regions', label: 'Regions', icon: '\u25A6' },
    ],
  },
  {
    label: 'Analysis',
    defaultOpen: true,
    items: [
      { id: 'disassembly', label: 'Disassembly', icon: '\u{1D4AE}' },
      { id: 'decompiler', label: 'Decompiler', icon: '{ }' },
      { id: 'cfg', label: 'CFG', icon: '\u22B6' },
      { id: 'functions', label: 'Functions', icon: '\u03BB' },
      { id: 'rtti', label: 'RTTI', icon: '\u25C8' },
    ],
  },
  {
    label: 'Scanning',
    defaultOpen: false,
    items: [
      { id: 'scanner', label: 'Patterns', icon: '\u29BF' },
      { id: 'strings', label: 'Strings', icon: 'T' },
      { id: 'xrefs', label: 'Xrefs', icon: '\u2192' },
      { id: 'write-tracer', label: 'Write Tracer', icon: '\u270E' },
      { id: 'diff', label: 'Diff', icon: '\u0394' },
    ],
  },
  {
    label: 'Tools',
    defaultOpen: false,
    items: [
      { id: 'emulator', label: 'Emulator', icon: '\u25B6' },
      { id: 'pointers', label: 'Pointers', icon: '\u21A3' },
      { id: 'vtable', label: 'VTable', icon: '\u25A4' },
      { id: 'mem-writer', label: 'Mem Writer', icon: '\u270E' },
      { id: 'expr-eval', label: 'Expr Eval', icon: '\u03B5' },
      { id: 'bookmarks', label: 'Bookmarks', icon: '\u2605' },
    ],
  },
];

const utilityItems: NavItem[] = [
  { id: 'console', label: 'Console', icon: '\u25B8' },
  { id: 'tasks', label: 'Tasks', icon: '\u22EF' },
  { id: 'cache', label: 'Cache', icon: '\u25E7' },
];

const settingsItem: NavItem = { id: 'settings', label: 'Settings', icon: '\u2699' };

const STORAGE_KEY = 'orpheus-sidebar-categories';

function loadCategoryState(): Record<string, boolean> {
  try {
    const stored = localStorage.getItem(STORAGE_KEY);
    if (stored) return JSON.parse(stored);
  } catch { /* ignore */ }
  return {};
}

function saveCategoryState(state: Record<string, boolean>) {
  localStorage.setItem(STORAGE_KEY, JSON.stringify(state));
}

const isTauri = typeof window !== 'undefined' && '__TAURI_INTERNALS__' in window;

async function tauriInvoke<T>(cmd: string, args?: Record<string, unknown>): Promise<T> {
  const { invoke } = await import('@tauri-apps/api/core');
  return invoke<T>(cmd, args);
}

interface DemoManifest { name: string; url: string; size: number; description: string; }
interface DemoProgress { phase: string; downloaded: number; total: number; message: string; path: string; }

function fmtGB(bytes: number): string {
  return `${(bytes / 1e9).toFixed(1)} GB`;
}

function Layout({ activePanel, onNavigate, dark, onToggleTheme, children }: LayoutProps) {
  const [collapsed, setCollapsed] = useState(false);
  const [dumpPath, setDumpPath] = useState('');
  const { connected, health } = useConnection();
  const dma = useDma();
  const config = orpheus.getConfig();

  // Try Demo (download-on-demand sample dump) — desktop app only
  const [demoManifest, setDemoManifest] = useState<DemoManifest | null>(null);
  const [demoConfirm, setDemoConfirm] = useState(false);
  const [demo, setDemo] = useState<DemoProgress | null>(null);
  const demoPollRef = useRef<ReturnType<typeof setInterval> | null>(null);
  const demoConnectedRef = useRef(false);
  const demoActive = demo !== null && ['downloading', 'verifying', 'extracting'].includes(demo.phase);

  const stopDemoPoll = useCallback(() => {
    if (demoPollRef.current) { clearInterval(demoPollRef.current); demoPollRef.current = null; }
  }, []);

  useEffect(() => () => stopDemoPoll(), [stopDemoPoll]);

  const openDemo = useCallback(async () => {
    try {
      if (!demoManifest) setDemoManifest(await tauriInvoke<DemoManifest>('get_demo_manifest'));
      setDemoConfirm(true);
    } catch (e: any) {
      // Surface the failure instead of a dead, silent button.
      setDemo({ phase: 'error', downloaded: 0, total: 0, message: 'Could not start the demo: ' + String(e?.message || e), path: '' });
    }
  }, [demoManifest]);

  const startDemo = useCallback(async () => {
    setDemoConfirm(false);
    demoConnectedRef.current = false;
    setDemo({ phase: 'downloading', downloaded: 0, total: demoManifest?.size ?? 0, message: 'Starting…', path: '' });
    try {
      await tauriInvoke('download_demo');
    } catch (e: any) {
      setDemo({ phase: 'error', downloaded: 0, total: 0, message: String(e?.message || e), path: '' });
      return;
    }
    stopDemoPoll();
    let pollErrors = 0;
    demoPollRef.current = setInterval(async () => {
      try {
        const p = await tauriInvoke<DemoProgress>('demo_progress');
        pollErrors = 0;
        if (p.phase === 'done') {
          // Guard against overlapping ticks both firing connect, then hand off to
          // the normal DMA connect UI (clearing the demo card) so a connect failure
          // surfaces via dma.error and the Try-Demo button comes back.
          if (demoConnectedRef.current) return;
          demoConnectedRef.current = true;
          stopDemoPoll();
          setDemo(null);
          if (p.path) dma.connect(p.path);
        } else {
          setDemo(p);
          if (p.phase === 'error') stopDemoPoll();
        }
      } catch {
        // Lost contact with the backend — after a few misses, stop and surface it
        // instead of spinning forever.
        if (++pollErrors >= 5) {
          stopDemoPoll();
          setDemo({ phase: 'error', downloaded: 0, total: 0, message: 'Lost contact with the download — please try again.', path: '' });
        }
      }
    }, 600);
  }, [demoManifest, dma, stopDemoPoll]);

  // Initialize open state from localStorage, falling back to defaultOpen
  const [openCategories, setOpenCategories] = useState<Record<string, boolean>>(() => {
    const stored = loadCategoryState();
    const initial: Record<string, boolean> = {};
    for (const cat of categories) {
      initial[cat.label] = stored[cat.label] ?? (cat.defaultOpen ?? false);
    }
    return initial;
  });

  // Auto-expand category containing active item
  useEffect(() => {
    for (const cat of categories) {
      if (cat.items.some((item) => item.id === activePanel)) {
        if (!openCategories[cat.label]) {
          setOpenCategories((prev) => {
            const next = { ...prev, [cat.label]: true };
            saveCategoryState(next);
            return next;
          });
        }
        break;
      }
    }
  }, [activePanel]); // eslint-disable-line react-hooks/exhaustive-deps

  const toggleCategory = useCallback((label: string) => {
    setOpenCategories((prev) => {
      const next = { ...prev, [label]: !prev[label] };
      saveCategoryState(next);
      return next;
    });
  }, []);

  const sidebarWidth = collapsed ? 60 : 240;

  const renderNavButton = (item: NavItem) => {
    const isActive = activePanel === item.id;
    return (
      <button
        key={item.id}
        onClick={() => onNavigate(item.id)}
        className="w-full flex items-center gap-3 px-3 h-9 rounded-lg text-sm relative cursor-pointer border-none outline-none"
        style={{
          background: 'transparent',
          color: isActive ? 'var(--text)' : 'var(--text-secondary)',
          fontWeight: isActive ? 500 : 400,
          transition: 'color 0.1s ease',
        }}
        onMouseEnter={(e) => {
          if (!isActive) {
            e.currentTarget.style.color = 'var(--text)';
          }
        }}
        onMouseLeave={(e) => {
          if (!isActive) {
            e.currentTarget.style.color = 'var(--text-secondary)';
          }
        }}
      >
        {isActive && (
          <motion.div
            className="nav-ring"
            layoutId="nav-ring"
            transition={{ type: 'spring', stiffness: 400, damping: 30 }}
          />
        )}
        <span className="text-base leading-none shrink-0 w-5 text-center relative z-10">
          {item.icon}
        </span>
        <AnimatePresence>
          {!collapsed && (
            <motion.span
              className="whitespace-nowrap relative z-10"
              initial={{ opacity: 0, x: -6 }}
              animate={{ opacity: 1, x: 0 }}
              exit={{ opacity: 0, x: -6 }}
              transition={{ duration: 0.12, ease: 'easeOut' }}
            >
              {item.label}
            </motion.span>
          )}
        </AnimatePresence>
      </button>
    );
  };

  return (
    <div className="h-screen flex flex-col overflow-hidden" style={{ background: 'var(--bg)', color: 'var(--text)' }}>
      {/* Main area: sidebar + content */}
      <div className="flex flex-1 min-h-0">
        {/* Sidebar */}
        <motion.aside
          className="flex flex-col relative z-10"
          style={{ background: 'var(--surface)', borderRight: '1px solid var(--border)' }}
          animate={{ width: sidebarWidth }}
          transition={{ type: 'spring', stiffness: 400, damping: 35 }}
        >
          {/* App title */}
          <div
            className="h-14 flex items-center px-5"
            style={{ borderBottom: '1px solid var(--border)' }}
          >
            <motion.div
              className="flex items-center gap-3 min-w-0"
              animate={{ opacity: 1 }}
            >
              <div
                className="w-7 h-7 rounded-lg flex items-center justify-center text-xs font-medium shrink-0"
                style={{ background: 'var(--text)', color: 'var(--bg)' }}
              >
                O
              </div>
              <AnimatePresence>
                {!collapsed && (
                  <motion.span
                    className="text-base font-medium tracking-tight whitespace-nowrap"
                    style={{ color: 'var(--text)' }}
                    initial={{ opacity: 0, width: 0 }}
                    animate={{ opacity: 1, width: 'auto' }}
                    exit={{ opacity: 0, width: 0 }}
                    transition={{ duration: 0.15, ease: 'easeInOut' }}
                  >
                    Orpheus
                  </motion.span>
                )}
              </AnimatePresence>
            </motion.div>
          </div>

          {/* Navigation */}
          <nav className="flex-1 py-3 px-2.5 overflow-auto">
            {collapsed ? (
              /* Collapsed: flat icon list, no categories */
              <div className="space-y-0.5">
                {categories.flatMap((cat) => cat.items).map(renderNavButton)}
              </div>
            ) : (
              /* Expanded: grouped categories */
              <div className="space-y-2">
                {categories.map((cat) => {
                  const isOpen = openCategories[cat.label];
                  return (
                    <div key={cat.label}>
                      {/* Category header */}
                      <button
                        onClick={() => toggleCategory(cat.label)}
                        className="w-full flex items-center gap-1.5 px-3 py-1.5 cursor-pointer border-none outline-none"
                        style={{
                          background: 'transparent',
                          color: 'var(--text-muted)',
                          transition: 'color 0.1s ease',
                        }}
                        onMouseEnter={(e) => {
                          e.currentTarget.style.color = 'var(--text-secondary)';
                        }}
                        onMouseLeave={(e) => {
                          e.currentTarget.style.color = 'var(--text-muted)';
                        }}
                      >
                        <motion.span
                          className="text-[9px] leading-none"
                          animate={{ rotate: isOpen ? 90 : 0 }}
                          transition={{ duration: 0.12, ease: 'easeOut' }}
                        >
                          {'\u25B8'}
                        </motion.span>
                        <span
                          className="text-[10px] font-medium uppercase tracking-widest select-none"
                        >
                          {cat.label}
                        </span>
                      </button>
                      {/* Category items */}
                      <AnimatePresence initial={false}>
                        {isOpen && (
                          <motion.div
                            className="space-y-0.5 overflow-hidden"
                            initial={{ height: 0, opacity: 0 }}
                            animate={{ height: 'auto', opacity: 1 }}
                            exit={{ height: 0, opacity: 0 }}
                            transition={{ duration: 0.15, ease: 'easeInOut' }}
                          >
                            {cat.items.map(renderNavButton)}
                          </motion.div>
                        )}
                      </AnimatePresence>
                    </div>
                  );
                })}
              </div>
            )}

            {/* Utility section divider */}
            <div className="pt-2 pb-1 px-3">
              <div style={{ borderTop: '1px solid var(--border)' }} />
            </div>

            <div className="space-y-0.5">
              {utilityItems.map(renderNavButton)}
            </div>
          </nav>

          {/* Settings nav item */}
          <div className="px-2.5 pb-0.5">
            {renderNavButton(settingsItem)}
          </div>

          {/* Theme toggle */}
          <div className="px-2.5 pb-1">
            <button
              onClick={onToggleTheme}
              className="w-full flex items-center justify-center h-8 rounded-lg cursor-pointer border-none outline-none"
              style={{
                color: 'var(--text-muted)',
                background: 'transparent',
                transition: 'color 0.1s ease, background 0.1s ease',
              }}
              onMouseEnter={(e) => {
                e.currentTarget.style.color = 'var(--text)';
                e.currentTarget.style.background = 'var(--hover)';
              }}
              onMouseLeave={(e) => {
                e.currentTarget.style.color = 'var(--text-muted)';
                e.currentTarget.style.background = 'transparent';
              }}
              title={dark ? 'Switch to light mode' : 'Switch to dark mode'}
            >
              <span className="text-sm">{dark ? '\u2600' : '\u263E'}</span>
            </button>
          </div>

          {/* Collapse toggle */}
          <div className="px-2.5 pb-2">
            <button
              onClick={() => setCollapsed(!collapsed)}
              className="w-full flex items-center justify-center h-8 rounded-lg cursor-pointer border-none outline-none"
              style={{
                color: 'var(--text-muted)',
                background: 'transparent',
                transition: 'color 0.1s ease, background 0.1s ease',
              }}
              onMouseEnter={(e) => {
                e.currentTarget.style.color = 'var(--text)';
                e.currentTarget.style.background = 'var(--hover)';
              }}
              onMouseLeave={(e) => {
                e.currentTarget.style.color = 'var(--text-muted)';
                e.currentTarget.style.background = 'transparent';
              }}
            >
              <motion.span
                className="text-sm"
                animate={{ rotate: collapsed ? 0 : 180 }}
                transition={{ duration: 0.15, ease: 'easeInOut' }}
              >
                {'\u00BB'}
              </motion.span>
            </button>
          </div>

          {/* DMA Connection */}
          <div className="px-2.5 pb-2" style={{ borderTop: '1px solid var(--border)', paddingTop: '8px' }}>
            {!dma.connected && (
              <>
                <button
                  onClick={() => dma.connect('fpga')}
                  disabled={dma.loading}
                  className="w-full flex items-center justify-center gap-2 h-9 rounded-lg text-sm cursor-pointer border-none outline-none"
                  style={{
                    background: 'var(--text)',
                    color: 'var(--bg)',
                    fontWeight: 500,
                    opacity: dma.loading ? 0.6 : 1,
                    transition: 'opacity 0.1s ease',
                  }}
                >
                  <span className="text-base leading-none">{dma.loading ? '\u23F3' : '\u26A1'}</span>
                  <AnimatePresence>
                    {!collapsed && (
                      <motion.span
                        className="whitespace-nowrap"
                        initial={{ opacity: 0, width: 0 }}
                        animate={{ opacity: 1, width: 'auto' }}
                        exit={{ opacity: 0, width: 0 }}
                        transition={{ duration: 0.15, ease: 'easeInOut' }}
                      >
                        {dma.loading ? 'Connecting...' : 'Connect DMA'}
                      </motion.span>
                    )}
                  </AnimatePresence>
                </button>
                {dma.error && !dma.loading && !collapsed && (
                  <p className="text-[11px] px-3 mt-1" style={{ color: 'var(--text-muted)', lineHeight: '1.3' }}>{dma.error}</p>
                )}
                {!collapsed && (
                  <div className="mt-2 flex flex-col gap-1">
                    <input
                      value={dumpPath}
                      onChange={(e) => setDumpPath(e.target.value)}
                      onKeyDown={(e) => { if (e.key === 'Enter' && dumpPath.trim()) dma.connect(dumpPath.trim()); }}
                      placeholder={'…or paste a memory dump path'}
                      spellCheck={false}
                      disabled={dma.loading}
                      className="w-full h-8 px-2 rounded-lg text-xs outline-none"
                      style={{ background: 'var(--surface)', color: 'var(--text)', border: '1px solid var(--border)' }}
                    />
                    <button
                      onClick={() => dumpPath.trim() && dma.connect(dumpPath.trim())}
                      disabled={dma.loading || !dumpPath.trim()}
                      className="w-full h-8 rounded-lg text-xs cursor-pointer outline-none"
                      style={{ background: 'var(--surface)', color: 'var(--text)', border: '1px solid var(--border)', opacity: (dma.loading || !dumpPath.trim()) ? 0.5 : 1 }}
                    >
                      Load memory dump
                    </button>
                    <p className="text-[10px] px-0.5" style={{ color: 'var(--text-muted)', lineHeight: 1.3 }}>
                      Full physical dump (DumpIt / .vmem / crash) &mdash; no hardware needed.
                    </p>

                    {isTauri && !demoConfirm && !demoActive && demo?.phase !== 'done' && demo?.phase !== 'error' && (
                      <button
                        onClick={openDemo}
                        disabled={dma.loading}
                        className="w-full h-8 rounded-lg text-xs cursor-pointer outline-none mt-0.5"
                        style={{ background: 'transparent', color: 'var(--text-secondary)', border: '1px dashed var(--border)', opacity: dma.loading ? 0.5 : 1 }}
                        title="Download a real sample memory image and analyze it — no hardware"
                      >
                        {'▶'} Try a demo &mdash; no hardware
                      </button>
                    )}

                    {demoConfirm && demoManifest && (
                      <div className="rounded-lg p-2 mt-1 flex flex-col gap-1.5" style={{ background: 'var(--bg)', border: '1px solid var(--border)' }}>
                        <span className="text-xs font-medium" style={{ color: 'var(--text)' }}>{demoManifest.name}</span>
                        <span className="text-[10px]" style={{ color: 'var(--text-muted)', lineHeight: 1.35 }}>{demoManifest.description}</span>
                        <span className="text-[10px] font-mono" style={{ color: 'var(--text-secondary)' }}>{fmtGB(demoManifest.size)} download</span>
                        <div className="flex gap-1 mt-0.5">
                          <button
                            onClick={startDemo}
                            className="flex-1 h-7 rounded-md text-xs cursor-pointer border-none outline-none"
                            style={{ background: 'var(--text)', color: 'var(--bg)', fontWeight: 500 }}
                          >
                            Download &amp; run
                          </button>
                          <button
                            onClick={() => setDemoConfirm(false)}
                            className="h-7 px-2 rounded-md text-xs cursor-pointer outline-none"
                            style={{ background: 'transparent', color: 'var(--text-muted)', border: '1px solid var(--border)' }}
                          >
                            Cancel
                          </button>
                        </div>
                      </div>
                    )}

                    {demo && demo.phase !== 'done' && (demoActive || demo.phase === 'error') && (
                      <div className="rounded-lg p-2 mt-1 flex flex-col gap-1" style={{ background: 'var(--bg)', border: '1px solid var(--border)' }}>
                        {demo.phase === 'error' ? (
                          <>
                            <span className="text-[11px]" style={{ color: 'var(--text)' }}>Demo failed</span>
                            <span className="text-[10px]" style={{ color: 'var(--text-muted)', lineHeight: 1.3 }}>{demo.message}</span>
                            <button
                              onClick={() => setDemo(null)}
                              className="h-7 rounded-md text-xs mt-0.5 cursor-pointer outline-none"
                              style={{ background: 'transparent', color: 'var(--text-secondary)', border: '1px solid var(--border)' }}
                            >
                              Dismiss
                            </button>
                          </>
                        ) : (
                          <>
                            <div className="flex items-center justify-between">
                              <span className="text-[11px] capitalize" style={{ color: 'var(--text-secondary)' }}>{demo.phase}&hellip;</span>
                              {demo.phase === 'downloading' && demo.total > 0 && (
                                <span className="text-[10px] font-mono" style={{ color: 'var(--text-muted)' }}>
                                  {Math.min(100, Math.floor((demo.downloaded / demo.total) * 100))}%
                                </span>
                              )}
                            </div>
                            <div className="w-full h-1.5 rounded-full overflow-hidden" style={{ background: 'var(--border)' }}>
                              <div
                                className="h-full rounded-full"
                                style={{
                                  width: demo.phase === 'downloading' && demo.total > 0 ? `${Math.min(100, (demo.downloaded / demo.total) * 100)}%` : '100%',
                                  background: 'var(--text)',
                                  opacity: demo.phase === 'downloading' ? 1 : 0.5,
                                  transition: 'width 0.3s ease',
                                }}
                              />
                            </div>
                            <span className="text-[10px] font-mono" style={{ color: 'var(--text-muted)' }}>
                              {demo.phase === 'downloading' && demo.total > 0 ? `${fmtGB(demo.downloaded)} / ${fmtGB(demo.total)}` : demo.message}
                            </span>
                          </>
                        )}
                      </div>
                    )}
                  </div>
                )}
              </>
            )}
            {dma.connected && (
              <div className="flex items-center gap-2 px-2">
                <div
                  className="w-2 h-2 rounded-full shrink-0"
                  style={{ background: 'var(--dot-connected)' }}
                />
                <AnimatePresence>
                  {!collapsed && (
                    <motion.div
                      className="flex items-center justify-between flex-1 min-w-0"
                      initial={{ opacity: 0, width: 0 }}
                      animate={{ opacity: 1, width: 'auto' }}
                      exit={{ opacity: 0, width: 0 }}
                      transition={{ duration: 0.15, ease: 'easeInOut' }}
                    >
                      <span className="text-xs truncate" style={{ color: 'var(--text-secondary)' }}>
                        DMA: {dma.deviceType || 'fpga'}
                      </span>
                      <button
                        onClick={() => dma.disconnect()}
                        className="text-xs cursor-pointer border-none outline-none shrink-0 ml-2 rounded px-1.5 py-0.5"
                        style={{
                          color: 'var(--text-muted)',
                          background: 'transparent',
                          transition: 'color 0.1s ease',
                        }}
                        onMouseEnter={(e) => { e.currentTarget.style.color = 'var(--text)'; }}
                        onMouseLeave={(e) => { e.currentTarget.style.color = 'var(--text-muted)'; }}
                        title="Disconnect DMA"
                      >
                        Disconnect
                      </button>
                    </motion.div>
                  )}
                </AnimatePresence>
              </div>
            )}
          </div>

          {/* Connection status */}
          <div className="px-4 py-2.5">
            <div className="flex items-center gap-2.5 min-w-0">
              <div
                className="w-2 h-2 rounded-full shrink-0"
                style={{
                  background: connected ? 'var(--dot-connected)' : 'var(--dot-disconnected)',
                }}
              />
              <AnimatePresence>
                {!collapsed && (
                  <motion.span
                    className="text-xs truncate"
                    style={{ color: 'var(--text-muted)' }}
                    initial={{ opacity: 0, width: 0 }}
                    animate={{ opacity: 1, width: 'auto' }}
                    exit={{ opacity: 0, width: 0 }}
                    transition={{ duration: 0.15, ease: 'easeInOut' }}
                  >
                    {connected ? 'Server Online' : 'Disconnected'}
                  </motion.span>
                )}
              </AnimatePresence>
            </div>
          </div>
        </motion.aside>

        {/* Main content */}
        <main className="flex-1 min-w-0 overflow-hidden" style={{ background: 'var(--bg)' }}>
          <AnimatePresence mode="wait">
            <motion.div
              key={activePanel}
              className="h-full"
              initial={{ opacity: 0, y: 4 }}
              animate={{ opacity: 1, y: 0 }}
              exit={{ opacity: 0, y: -4 }}
              transition={{ duration: 0.12, ease: 'easeOut' }}
            >
              {children}
            </motion.div>
          </AnimatePresence>
        </main>
      </div>

      {/* Status bar */}
      <div
        className="h-7 flex items-center justify-between px-4 text-[11px] shrink-0"
        style={{
          background: 'var(--surface)',
          borderTop: '1px solid var(--border)',
          color: 'var(--text-muted)',
        }}
      >
        {/* Left: connection + process */}
        <div className="flex items-center gap-3">
          <div className="flex items-center gap-1.5">
            <div
              className="w-1.5 h-1.5 rounded-full"
              style={{
                background: connected ? 'var(--dot-connected)' : 'var(--dot-disconnected)',
              }}
            />
            <span style={{ fontWeight: 300 }}>{connected ? 'Online' : 'Offline'}</span>
          </div>
          {connected && (
            <>
              <span style={{ color: 'var(--border)' }}>|</span>
              <span style={{ fontWeight: 300 }}>
                DMA: {dma.connected ? dma.deviceType || 'fpga' : 'not connected'}
              </span>
            </>
          )}
          {health?.version && (
            <>
              <span style={{ color: 'var(--border)' }}>|</span>
              <span className="font-mono" style={{ color: 'var(--text-secondary)', fontWeight: 400 }}>
                v{health.version}
              </span>
            </>
          )}
        </div>

        {/* Right: server URL */}
        <div className="flex items-center gap-2">
          <span className="font-mono" style={{ color: 'var(--text-muted)', fontWeight: 300 }}>
            {config.baseUrl}
          </span>
        </div>
      </div>
    </div>
  );
}

export default Layout;
