// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief What stream bridges and launched processes may reach, and every check against it.
 *
 * An agent can be steered by text it reads, values read from a graph included, so each check
 * here refuses by name and nothing is clipped or guessed. The policy comes from the server's
 * config file (the same `--config` file and the same `allowedEndpoints` list and
 * {@link checkHost} as `connect`; this module adds its keys to {@link CONFIG_KEYS}) and its
 * flags, never from a tool argument.
 */

import { lstatSync, readFileSync, realpathSync, statSync } from 'node:fs';
import { isIP } from 'node:net';
import { basename, dirname, isAbsolute, join, relative, resolve, sep } from 'node:path';
import { CapError } from './errors.js';
import { checkHost, CONFIG_KEYS, EMPTY_POLICY } from './policy.js';
import type { Policy } from './policy.js';

/** @brief One program on the executable allowlist. */
export interface ProgramRule {
  /** @brief Its absolute path. The agent names it by this path or by its base name. */
  readonly path: string;
  /** @brief When set, a regular expression every argument must match. */
  readonly argPattern?: string;
}

/** @brief Whether launched processes run under bubblewrap: when it works, always, or never. */
export type SandboxMode = 'auto' | 'require' | 'off';

/** @brief The stream policy: the config file's contents plus the two opt-in flags. */
export interface StreamPolicy {
  /** @brief `--allow-remote`: a non-loopback endpoint on `allowedEndpoints` may be used. */
  readonly allowRemote: boolean;
  /** @brief The server's endpoint policy: the one `allowedEndpoints` list, loopback included. */
  readonly endpoints: Policy;
  /** @brief `--allow-launch`: programs on {@link StreamPolicy.programs} may be launched. */
  readonly allowLaunch: boolean;
  /** @brief The executable allowlist. */
  readonly programs: readonly ProgramRule[];
  /** @brief The one working folder, resolved: a launched process's cwd and the only place a file path may point. */
  readonly workdir: string | null;
  /** @brief A launched process's whole environment. Nothing of the server's own is passed on. */
  readonly env: Readonly<Record<string, string>>;
  /** @brief The sandbox mode. */
  readonly sandbox: SandboxMode;
  /** @brief The bubblewrap binary. */
  readonly bwrap: string;
  /** @brief The Python that runs the GStreamer pipeline check. */
  readonly python: string;
  /** @brief GStreamer factories allowed between the ends of a launched pipeline. */
  readonly gstElements: readonly string[];
  /** @brief GStreamer source factories allowed besides the bridge end `fdsrc`. */
  readonly gstSources: readonly string[];
  /** @brief GStreamer sink factories allowed besides the bridge end `fdsink`. */
  readonly gstSinks: readonly string[];
}

/** @brief The default middle elements: converters, scalers, coders, (de)muxers, parsers, queues and caps filters. */
export const DEFAULT_GST_ELEMENTS: readonly string[] = Object.freeze([
  'capsfilter', 'queue', 'tee', 'videoconvert', 'videoscale', 'videorate', 'audioconvert', 'audioresample',
  'audiorate', 'rawvideoparse', 'rawaudioparse', 'jpegenc', 'jpegdec', 'pngenc', 'pngdec', 'x264enc',
  'openh264enc', 'openh264dec', 'avdec_h264', 'vp8enc', 'vp8dec', 'vp9enc', 'vp9dec', 'theoraenc',
  'theoradec', 'vorbisenc', 'vorbisdec', 'opusenc', 'opusdec', 'h264parse', 'h265parse', 'jpegparse',
  'rtph264pay', 'rtph264depay', 'rtpjpegpay', 'rtpjpegdepay', 'matroskamux', 'matroskademux', 'mp4mux',
  'qtdemux', 'oggmux', 'oggdemux', 'mpegtsmux', 'tsdemux', 'gdppay', 'gdpdepay',
]);
/** @brief The default sources: the test sources. */
export const DEFAULT_GST_SOURCES: readonly string[] = Object.freeze(['videotestsrc', 'audiotestsrc']);
/** @brief The default sinks: `fakesink`. */
export const DEFAULT_GST_SINKS: readonly string[] = Object.freeze(['fakesink']);

/** @brief The config-file keys this module reads, added to {@link CONFIG_KEYS} when it loads. */
export const STREAM_CONFIG_KEYS: readonly string[] = Object.freeze(['programs', 'workdir', 'env', 'sandbox', 'bwrap', 'python', 'gst']);
for (const k of STREAM_CONFIG_KEYS) CONFIG_KEYS.add(k);

/**
 * @brief Read the stream policy from the JSON file at @p file (or none), the endpoint policy
 * already read from it, and the two flags.
 *
 * The file's keys, beside `allowedEndpoints`: `programs` (`{path, argPattern?}`), `workdir`,
 * `env` (string values), `sandbox` (`auto` | `require` | `off`, default `auto`), `bwrap`, `python`,
 * and `gst` (`{elements?, sources?, sinks?}`, each replacing its default). A relative program
 * path, a program named twice by base name, or `--allow-launch` with no `workdir` is an error at
 * startup; an unknown key is refused by the endpoint policy's reader.
 *
 * @throws {RangeError} on any of those, or a file that is not that JSON
 */
export function policyFrom(file: string | null, endpoints: Policy, allowRemote: boolean, allowLaunch: boolean): StreamPolicy {
  const raw: Record<string, unknown> = file === null ? {} : JSON.parse(readFileSync(file, 'utf8'));
  const bad = (what: string) => new RangeError(`${file}: ${what}`);
  const strings = (v: unknown, what: string, dflt: readonly string[]): readonly string[] => {
    if (v === undefined) return dflt;
    if (!Array.isArray(v) || !v.every((s) => typeof s === 'string')) throw bad(`${what} must be an array of strings`);
    return Object.freeze([...v]);
  };
  const text = (v: unknown, what: string, dflt: string): string => {
    if (v === undefined) return dflt;
    if (typeof v !== 'string' || !isAbsolute(v)) throw bad(`${what} must be an absolute path`);
    return v;
  };
  const programs = ((raw.programs ?? []) as ProgramRule[]).map((r) => {
    if (typeof r?.path !== 'string' || !isAbsolute(r.path) || !statSync(r.path).isFile()) throw bad('each program needs an absolute path to a file');
    if (r.argPattern !== undefined) new RegExp(r.argPattern);
    return Object.freeze({ path: r.path, argPattern: r.argPattern });
  });
  const names = programs.map((r) => basename(r.path));
  if (new Set(names).size !== names.length) throw bad('two programs share a base name');
  const workdir = raw.workdir === undefined ? null : realpathSync(text(raw.workdir, 'workdir', ''));
  if (workdir !== null && !statSync(workdir).isDirectory()) throw bad('workdir is not a folder');
  if (allowLaunch && workdir === null) throw bad('--allow-launch needs a workdir');
  const env = (raw.env ?? {}) as Record<string, unknown>;
  if (typeof env !== 'object' || !Object.values(env).every((v) => typeof v === 'string')) throw bad('env values must be strings');
  const sandbox = (raw.sandbox ?? 'auto') as SandboxMode;
  if (!['auto', 'require', 'off'].includes(sandbox)) throw bad('sandbox must be auto, require or off');
  const gst = (raw.gst ?? {}) as Record<string, unknown>;
  for (const k of Object.keys(gst)) if (!['elements', 'sources', 'sinks'].includes(k)) throw bad(`unknown key gst.${k}`);
  return Object.freeze({
    allowRemote,
    endpoints,
    allowLaunch,
    programs: Object.freeze(programs),
    workdir,
    env: Object.freeze({ ...(env as Record<string, string>) }),
    sandbox,
    bwrap: text(raw.bwrap, 'bwrap', '/usr/bin/bwrap'),
    python: text(raw.python, 'python', '/usr/bin/python3'),
    gstElements: strings(gst.elements, 'gst.elements', DEFAULT_GST_ELEMENTS),
    gstSources: strings(gst.sources, 'gst.sources', DEFAULT_GST_SOURCES),
    gstSinks: strings(gst.sinks, 'gst.sinks', DEFAULT_GST_SINKS),
  });
}

/** @brief The policy with every opt-in off: what a server with no `stream` config enforces. */
export const CLOSED_POLICY: StreamPolicy = policyFrom(null, EMPTY_POLICY, false, false);

/** @brief Whether @p host is a loopback address or `localhost`. */
function isLoopback(host: string): boolean {
  const h = host.toLowerCase().replace(/^\[(.*)\]$/, '$1');
  const f = isIP(h);
  return h === 'localhost' || (f === 4 && h.startsWith('127.')) || (f === 6 && h === '::1');
}

/**
 * @brief Refuse @p host on @p port unless a bridge or a launched pipeline may use it: it must be
 * on `allowedEndpoints` (loopback too, as for `connect`; a bare host allows any of its ports, a
 * `host:port` entry that port only, and an unknown port matches no `host:port` entry), and a non-loopback
 * host also needs `--allow-remote`. A host name matches only as written; it is never resolved here.
 * @throws {CapError} naming the host and the rule
 */
export function checkEndpoint(p: StreamPolicy, host: string, what: string, port?: number): void {
  if (!p.allowRemote && !isLoopback(host)) throw new CapError(`${what}: host ${JSON.stringify(host)} is not loopback and remote endpoints are off (start with --allow-remote and list it in allowedEndpoints)`);
  checkHost(p.endpoints, host, false, what, port);
}

/**
 * @brief Resolve @p target against the working folder, following `..` and every symbolic link,
 * and refuse it unless it stays inside. A path that does not exist yet resolves through its
 * nearest existing parent; a dangling symbolic link is refused.
 * @returns the resolved path
 * @throws {CapError} naming the path and the rule
 */
export function insideWorkdir(p: StreamPolicy, target: string, what: string): string {
  if (p.workdir === null) throw new CapError(`${what}: ${JSON.stringify(target)} is a file path and no workdir is configured`);
  const real = realOrParent(resolve(p.workdir, target), what);
  const rel = relative(p.workdir, real);
  if (rel === '..' || rel.startsWith(`..${sep}`) || isAbsolute(rel)) {
    throw new CapError(`${what}: ${JSON.stringify(target)} resolves to ${real}, outside the workdir ${p.workdir}`);
  }
  return real;
}

/** @brief The real path of @p abs, or of its nearest existing parent joined with the rest. */
function realOrParent(abs: string, what: string): string {
  try {
    return realpathSync(abs);
  } catch (err) {
    if ((err as NodeJS.ErrnoException).code !== 'ENOENT') throw new CapError(`${what}: ${abs}: ${(err as Error).message}`);
  }
  let dangling = true;
  try {
    lstatSync(abs);
  } catch {
    dangling = false;
  }
  if (dangling) throw new CapError(`${what}: ${abs} is a dangling symbolic link`);
  const parent = dirname(abs);
  return parent === abs ? abs : join(realOrParent(parent, what), basename(abs));
}

/** @brief Characters a shell would act on. An argument carrying one is refused: arguments are argv, never a shell. */
export const SHELL_META = /[\x00-\x1f\x7f;&|`$<>*?~\\'"]/;

/**
 * @brief Refuse a launch unless launching is on, @p program is on the allowlist (by absolute
 * path or base name) and every argument passes {@link SHELL_META} and the program's `argPattern`.
 * @returns the program's rule
 * @throws {CapError} naming the program or the argument and the rule
 */
export function checkLaunch(p: StreamPolicy, program: string, args: readonly unknown[]): ProgramRule {
  if (!p.allowLaunch) throw new CapError('launching is off (start the server with --allow-launch and list the program in its config)');
  const rule = p.programs.find((r) => r.path === program || (!program.includes('/') && basename(r.path) === program));
  if (!rule) throw new CapError(`program ${JSON.stringify(program)} is not on the executable allowlist`);
  const pattern = rule.argPattern === undefined ? null : new RegExp(rule.argPattern);
  args.forEach((a, i) => {
    if (typeof a !== 'string') throw new CapError(`argument ${i} is not a string`);
    if (SHELL_META.test(a)) throw new CapError(`argument ${i} ${JSON.stringify(a)} carries a shell metacharacter; arguments are argv, never a shell`);
    if (pattern && !pattern.test(a)) throw new CapError(`argument ${i} ${JSON.stringify(a)} does not match ${basename(rule.path)}'s argPattern`);
  });
  return rule;
}

/** @brief One element of a parsed pipeline, as the checker reports it. */
export interface GstElement {
  /** @brief Its factory name. */
  readonly factory: string;
  /** @brief It has no sink pad template: a source. */
  readonly source: boolean;
  /** @brief It has no source pad template: a sink. */
  readonly sink: boolean;
  /** @brief Every readable property: its value, and whether that is the default. */
  readonly props: Readonly<Record<string, { readonly v: unknown; readonly d: boolean }>>;
}

/** @brief Which of a launched process's stdio ends are on a bridge. */
export interface Wiring {
  /** @brief stdin is fed by an out-bridge. */
  readonly stdin: boolean;
  /** @brief stdout feeds an in-bridge. */
  readonly stdout: boolean;
}

const CONTAINERS = new Set(['pipeline', 'bin']);
/** @brief File elements: the properties that are paths, checked against the workdir. */
const FILE_PROPS: Readonly<Record<string, readonly string[]>> = {
  filesrc: ['location'], filesink: ['location'], multifilesrc: ['location'], multifilesink: ['location'],
  splitmuxsrc: ['location'], splitmuxsink: ['location'],
};
/** @brief Network elements: the properties that are hosts (or `host:port` lists), checked against allowedEndpoints. */
const HOST_PROPS: Readonly<Record<string, readonly string[]>> = {
  udpsrc: ['address'], udpsink: ['host'], multiudpsink: ['clients'], tcpclientsrc: ['host'], tcpclientsink: ['host'],
  tcpserversrc: ['host'], tcpserversink: ['host'],
};
/** @brief Elements whose properties are URIs: the scheme's host, or a `file:` path, is checked. */
const URI_PROPS: Readonly<Record<string, readonly string[]>> = {
  udpsrc: ['uri'], souphttpsrc: ['location', 'proxy'], rtspsrc: ['location', 'proxy'],
};
/** @brief A property name that reaches outside: on an element not recognised above, set to other than its default, it is refused. */
export const OUTWARD = /(^|-)(location|uri|host|address|clients|path|file|filename|socket|device|dir|directory|proxy)($|-)/;

/**
 * @brief Check a parsed pipeline against the policy, before anything runs.
 *
 * Shape: every end is a bridge end (`fdsrc fd=0` with stdin on a bridge, `fdsink fd=1` with
 * stdout on a bridge) or an allowed source or sink, and at least one end is a bridge. Every
 * other element is on the element allowlist. File, network and URI properties are checked
 * whatever their value. Any other outward property (name matching {@link OUTWARD}) set to other than
 * its default, on an element the server cannot check, is refused; left at its default it is
 * accepted, so an encoder with an unused `stats-file` still runs.
 * @throws {CapError} naming the element and the rule
 */
export function checkPipeline(p: StreamPolicy, elements: readonly GstElement[], wired: Wiring): void {
  let bridgeEnds = 0;
  for (const el of elements) {
    if (CONTAINERS.has(el.factory)) continue;
    const fd = el.props.fd?.v;
    if (el.factory === 'fdsrc' || el.factory === 'fdsink') {
      const ok = el.factory === 'fdsrc' ? fd === 0 && wired.stdin : fd === 1 && wired.stdout;
      if (!ok) throw new CapError(`${el.factory} is a bridge end only: ${el.factory === 'fdsrc' ? 'fd=0 with stdin' : 'fd=1 with stdout'} on a bridge`);
      bridgeEnds++;
      continue;
    }
    const [list, kind] = el.source ? ([p.gstSources, 'source'] as const) : el.sink ? ([p.gstSinks, 'sink'] as const) : ([p.gstElements, 'element'] as const);
    if (!list.includes(el.factory)) throw new CapError(`element ${el.factory} is not on the ${kind} allowlist`);
    const checked = new Set<string>();
    for (const name of FILE_PROPS[el.factory] ?? []) {
      checked.add(name);
      const v = el.props[name]?.v;
      if (typeof v === 'string') insideWorkdir(p, v, `${el.factory} ${name}`);
    }
    for (const name of HOST_PROPS[el.factory] ?? []) {
      checked.add(name);
      const v = el.props[name]?.v;
      if (typeof v !== 'string') continue;
      const port = el.props.port?.v;
      const ends: [string, number | undefined][] =
        name === 'clients'
          ? v.split(',').filter((c) => c !== '').map((c) => (c.includes(':') ? [c.slice(0, c.lastIndexOf(':')), Number(c.slice(c.lastIndexOf(':') + 1))] : [c, undefined]))
          : [[v, typeof port === 'number' ? port : undefined]];
      for (const [h, pt] of ends) checkEndpoint(p, h, `${el.factory} ${name}`, pt);
    }
    for (const name of URI_PROPS[el.factory] ?? []) {
      checked.add(name);
      const v = el.props[name]?.v;
      if (typeof v === 'string') checkUri(p, v, `${el.factory} ${name}`);
    }
    for (const [name, { d }] of Object.entries(el.props)) {
      if (!checked.has(name) && !d && OUTWARD.test(name)) throw new CapError(`element ${el.factory}: property ${name} reaches outside and is not one the server checks`);
    }
  }
  if (bridgeEnds === 0) throw new CapError('a launched pipeline starts or ends at a bridge: fdsrc fd=0 with stdin on a bridge, or fdsink fd=1 with stdout on a bridge');
}

/** @brief Refuse a URI unless its host is allowed, or it is a `file:` URI inside the workdir. */
function checkUri(p: StreamPolicy, v: string, what: string): void {
  let u: URL;
  try {
    u = new URL(v);
  } catch {
    throw new CapError(`${what}: ${JSON.stringify(v)} is not a URI`);
  }
  if (u.protocol === 'file:') insideWorkdir(p, decodeURIComponent(u.pathname), what);
  else if (u.hostname === '') throw new CapError(`${what}: ${JSON.stringify(v)} names no host`);
  else checkEndpoint(p, u.hostname, what, u.port !== '' ? Number(u.port) : DEFAULT_PORTS[u.protocol]);
}

/** @brief The port a URI names when it names none, by scheme; an unknown scheme has none. */
const DEFAULT_PORTS: Readonly<Record<string, number>> = { 'http:': 80, 'https:': 443, 'rtsp:': 554, 'rtsps:': 322 };
