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

/** @brief The server's bridge folder under the workdir, where `unix:` and `fifo:` endpoints live; read-only in the sandbox. */
export const BRIDGE_DIR = '.bridges';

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
  if (raw.programs !== undefined && !Array.isArray(raw.programs)) throw bad('programs must be an array of {path, argPattern?}');
  const programs = ((raw.programs ?? []) as ProgramRule[]).map((r) => {
    if (typeof r?.path !== 'string' || !isAbsolute(r.path) || !statSync(r.path).isFile()) throw bad('each program needs an absolute path to a file');
    if (r.argPattern !== undefined && typeof r.argPattern !== 'string') throw bad('argPattern must be a string');
    if (r.argPattern !== undefined) new RegExp(r.argPattern);
    // A GStreamer helper takes plugin files and paths as plain arguments; only a pattern keeps it to names.
    const name = basename(r.path);
    if (name.startsWith('gst-') && name !== 'gst-launch-1.0' && r.argPattern === undefined) throw bad(`${name} needs an argPattern (for example [a-z0-9_-]+): without one it takes a plugin file`);
    return Object.freeze({ path: r.path, argPattern: r.argPattern });
  });
  const names = programs.map((r) => basename(r.path));
  if (new Set(names).size !== names.length) throw bad('two programs share a base name');
  const workdir = raw.workdir === undefined ? null : realpathSync(text(raw.workdir, 'workdir', ''));
  if (workdir !== null && !statSync(workdir).isDirectory()) throw bad('workdir is not a folder');
  if (allowLaunch && workdir === null) throw bad('--allow-launch needs a workdir');
  const bwrap = text(raw.bwrap, 'bwrap', '/usr/bin/bwrap');
  const python = text(raw.python, 'python', '/usr/bin/python3');
  if (workdir !== null) {
    for (const exe of [...programs.map((r) => r.path), bwrap, python]) {
      let real = exe;
      try {
        real = realpathSync(exe);
      } catch {
        // A missing bwrap or python is reported when it is used.
      }
      const rel = relative(workdir, real);
      if (!rel.startsWith('..') && !isAbsolute(rel)) throw bad(`${exe} lies inside the writable workdir; a launched program could replace it`);
    }
  }
  const env = (raw.env ?? {}) as Record<string, unknown>;
  if (env === null || typeof env !== 'object' || Array.isArray(env) || !Object.values(env).every((v) => typeof v === 'string')) throw bad('env must be an object of strings');
  const sandbox = (raw.sandbox ?? 'auto') as SandboxMode;
  if (!['auto', 'require', 'off'].includes(sandbox)) throw bad('sandbox must be auto, require or off');
  // A launched program never gets the network; without the sandbox nothing keeps a
  // non-GStreamer program off it, so remote endpoints and unsandboxed launching do not mix.
  if (allowLaunch && allowRemote && sandbox === 'off') throw bad('--allow-launch with --allow-remote needs the sandbox (sandbox "auto" or "require"); without it a launched program could reach the network');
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
    bwrap,
    python,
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
 * nearest existing parent; a dangling symbolic link is refused. The refusal names only
 * @p target, never what it resolved to.
 * @returns the resolved path
 * @throws {CapError} naming the path and the rule
 */
export function insideWorkdir(p: StreamPolicy, target: string, what: string): string {
  // One refusal for every way out, naming only what the caller gave: never the resolved path or
  // an errno, which would tell a caller what lies outside.
  const refuse = () => new CapError(`${what}: ${JSON.stringify(target)} is not inside the workdir`);
  if (p.workdir === null) throw new CapError(`${what}: ${JSON.stringify(target)} is a file path and no workdir is configured`);
  const real = realOrParent(resolve(p.workdir, target));
  if (real === null) throw refuse();
  const rel = relative(p.workdir, real);
  if (rel === '..' || rel.startsWith(`..${sep}`) || isAbsolute(rel)) throw refuse();
  return real;
}

/** @brief The real path of @p abs, or of its nearest existing parent joined with the rest; `null` on a dangling link or any other error. */
function realOrParent(abs: string): string | null {
  try {
    return realpathSync(abs);
  } catch (err) {
    if ((err as NodeJS.ErrnoException).code !== 'ENOENT') return null;
  }
  try {
    lstatSync(abs);
    return null; // It exists but does not resolve: a dangling symbolic link.
  } catch {
    // Nothing there yet: resolve through the parent.
  }
  const parent = dirname(abs);
  if (parent === abs) return abs;
  const up = realOrParent(parent);
  return up === null ? null : join(up, basename(abs));
}

/** @brief Characters a shell would act on. An argument carrying one is refused: arguments are argv, never a shell. */
export const SHELL_META = /[\x00-\x1f\x7f;&|`$<>*?~\\'"]/;

/**
 * @brief Refuse a launch unless launching is on, @p program is on the allowlist (by absolute
 * path or base name) and every argument passes {@link SHELL_META} and the program's `argPattern`,
 * which must match the whole argument. A `--gst-*` option is refused for every `gst-*` program.
 * @returns the program's rule
 * @throws {CapError} naming the program or the argument and the rule
 */
export function checkLaunch(p: StreamPolicy, program: string, args: readonly unknown[]): ProgramRule {
  if (!p.allowLaunch) throw new CapError('launching is off (start the server with --allow-launch and list the program in its config)');
  const rule = p.programs.find((r) => r.path === program || (!program.includes('/') && basename(r.path) === program));
  if (!rule) throw new CapError(`program ${JSON.stringify(program)} is not on the executable allowlist`);
  const pattern = rule.argPattern === undefined ? null : new RegExp(`^(?:${rule.argPattern})$`);
  const gst = basename(rule.path).startsWith('gst-');
  args.forEach((a, i) => {
    if (typeof a !== 'string') throw new CapError(`argument ${i} is not a string`);
    if (gst && a.startsWith('--gst-')) throw new CapError(`argument ${i} ${JSON.stringify(a)}: --gst-* options are refused for every GStreamer tool (they load plugins and set paths)`);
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
  /**
   * @brief Every writable property: its value, whether it equals what a fresh instance of the
   * same factory holds (`d`), its kind (`scalar`, `enum`, `string`, `strv`, `object`, `boxed` or
   * `other`), `wo` when it is write-only (judged by the pipeline text), and `ur` when reading it
   * failed (refused unless classified safe).
   */
  readonly props: Readonly<Record<string, { readonly v: unknown; readonly d: boolean; readonly k?: string; readonly s?: boolean; readonly wo?: boolean; readonly ur?: boolean }>>;
}

/** @brief Which of a launched process's stdio ends are on a bridge. */
export interface Wiring {
  /** @brief stdin is fed by an out-bridge. */
  readonly stdin: boolean;
  /** @brief stdout feeds an in-bridge. */
  readonly stdout: boolean;
}

const CONTAINERS = new Set(['pipeline', 'bin']);
/** @brief Factories the checker always lets GStreamer build: the containers, caps filters and the bridge ends. */
export const ALWAYS_BUILT: readonly string[] = Object.freeze(['pipeline', 'bin', 'capsfilter', 'fdsrc', 'fdsink']);

/**
 * @brief Network sources and sinks, refused by name: a launched program never gets the network,
 * and remote streams come in and go out only through bridges, which check `allowedEndpoints`.
 */
export const NETWORK_ELEMENT = /^(udp|multiudp|dynudp|tcp|souphttp|neonhttp|curl|rtsp|rtmp|srt(?!enc|dec)|rist|mqtt|zmq|webrtc|whip|whep|ndi|shout2|socket|multisocket|gio|uri|playbin|rtpbin$|rtpsession$|hls|dash|adaptivedemux|icecast)/;

/** @brief The refusal of network element @p factory, with the bridge to use instead. */
export function networkRefusal(factory: string): string {
  return `element ${factory} is a network element: a launched pipeline gets no network; put a bridge end there (fdsrc with stdin, fdsink with stdout) and open a udp: or tcp: bridge on an allowedEndpoints host`;
}

/**
 * @brief The property table. Every writable string property of an element the server allows is
 * one of: a path checked against the workdir (`file`), refused when set (`refused`), or harmless
 * (`safe`); any other property whose name matches {@link OUTWARD} is `outward`. A non-scalar
 * property in none of these, set to other than its default, is refused, and so is any element
 * the operator has not listed. Listing an element vouches for it: the table checks its
 * properties, not what the element does with them once it runs. `gst.test.mjs` audits every default element against it.
 */
const FILE_PROPS: Readonly<Record<string, readonly string[]>> = {
  filesrc: ['location'], filesink: ['location'], multifilesrc: ['location'], multifilesink: ['location'],
  splitmuxsrc: ['location'], splitmuxsink: ['location'], queue2: ['temp-template'], downloadbuffer: ['temp-template'],
};
/** @brief Properties refused whenever set: free-form option strings that can name files (x264enc `dump-yuv`, `stats`, `cqmfile`, `opencl-clbin`). */
export const REFUSED_PROPS: ReadonlySet<string> = new Set(['option-string', 'bonding-addresses', 'stun-server', 'turn-server']);
/** @brief String properties known to name nothing outside the process. */
export const SAFE_STRING_PROPS: ReadonlySet<string> = new Set([
  'writing-app', 'sprop-parameter-sets', 'doctype', 'application-name', 'muxer-name', 'colorimetry',
  // Values that name nothing outside: caps, fractions, number arrays, matrices, flag lists,
  // converter options, a date and a program map.
  'caps', 'pixel-aspect-ratio', 'framerate', 'channel-positions', 'mix-matrix', 'plane-strides', 'plane-offsets',
  'temporal-scalability-target-bitrate', 'temporal-scalability-layer-id', 'temporal-scalability-rate-decimator',
  'timebase', 'temporal-scalability-layer-flags', 'temporal-scalability-layer-sync-flags', 'converter-config',
  'creation-time', 'prog-map',
]);
/** @brief A property name that reaches outside: on an element not recognised above, set to other than its default, it is refused. */
export const OUTWARD = /(^|-)(location|uri|host|address|addresses|clients|path|file|filename|socket|device|dir|directory|proxy|server|template|url)($|-)/;

/**
 * @brief Properties an element fills in itself at construction, so they never read as their
 * default: accepted in the form the element gives them, refused otherwise. The qtmux family
 * (mp4mux, qtmux, 3gppmux, mj2mux, ismlmux) names a temporary `faststart-file` of its own.
 */
const GENERATED_PROPS: Readonly<Record<string, readonly string[]>> = Object.fromEntries(
  ['mp4mux', 'qtmux', '3gppmux', 'mj2mux', 'ismlmux'].map((f) => [f, ['faststart-file']]),
);

/** @brief How the server treats property @p name of element @p factory: `file`, `generated`, `refused`, `outward`, `safe`, or `null` when unclassified. */
export function propertyClass(factory: string, name: string): 'file' | 'generated' | 'refused' | 'outward' | 'safe' | null {
  if ((FILE_PROPS[factory] ?? []).includes(name)) return 'file';
  if ((GENERATED_PROPS[factory] ?? []).includes(name)) return 'generated';
  if (REFUSED_PROPS.has(name)) return 'refused';
  if (OUTWARD.test(name)) return 'outward';
  if (SAFE_STRING_PROPS.has(name)) return 'safe';
  return null;
}

/**
 * @brief Check a parsed pipeline against the policy, before anything runs.
 *
 * Shape: every end is a bridge end (`fdsrc fd=0` with stdin on a bridge, `fdsink fd=1` with
 * stdout on a bridge) or an allowed source or sink, and at least one end is a bridge. A network
 * element is refused by name. Every other element is on its allowlist.
 *
 * Properties are judged by value: `d` says whether a property holds what a fresh instance of
 * the same factory holds, however the pipeline spelt its name. File properties resolve inside
 * the workdir whatever their value. A property {@link propertyClass} calls `refused` or
 * `outward`, or an unclassified one of any kind but scalar or enum, that differs from the fresh
 * instance is refused; so is an element's own `generated` property unless it has the form the
 * element gives it (`<tmpdir>/qtmux<n>`). A property that could not be read is refused unless
 * classified safe. Only a write-only property, whose value cannot be read, is judged by
 * @p pipeline, the text the parser got; a child property or a preset is refused there.
 * @param pipeline the exact arguments the elements were parsed from, options excluded ({@link splitGstArgs})
 * @param tmpdir the checker's temporary folder, where an element names its own files
 * @throws {CapError} naming the element and the rule
 */
export function checkPipeline(p: StreamPolicy, elements: readonly GstElement[], wired: Wiring, pipeline: readonly string[], tmpdir: string): void {
  const line = pipeline.join(' ');
  if (pipeline.some((a) => a.startsWith('-'))) throw new CapError('the pipeline text carries an option; check splitGstArgs(args).pipeline');
  refuseText(line);
  let bridgeEnds = 0;
  for (const el of elements) {
    if (CONTAINERS.has(el.factory)) continue;
    if (NETWORK_ELEMENT.test(el.factory)) throw new CapError(networkRefusal(el.factory));
    const fd = el.props.fd?.v;
    if (el.factory === 'fdsrc' || el.factory === 'fdsink') {
      // fdsrc reports fd -1 until it starts when fd was never set; it then reads its default, 0.
      const ok = el.factory === 'fdsrc' ? (fd === 0 || fd === -1) && wired.stdin : fd === 1 && wired.stdout;
      if (!ok) throw new CapError(`${el.factory} is a bridge end only: ${el.factory === 'fdsrc' ? 'fd=0 with stdin' : 'fd=1 with stdout'} on a bridge`);
      bridgeEnds++;
      continue;
    }
    const [list, kind] = el.source ? ([p.gstSources, 'source'] as const) : el.sink ? ([p.gstSinks, 'sink'] as const) : ([p.gstElements, 'element'] as const);
    if (!list.includes(el.factory)) throw new CapError(`element ${el.factory} is not on the ${kind} allowlist`);
    for (const [name, { v, d, k, s: isString, wo, ur }] of Object.entries(el.props)) {
      const cls = propertyClass(el.factory, name);
      const kind = k ?? (isString ? 'string' : 'scalar');
      const refuse = (why: string) => new CapError(`element ${el.factory}: property ${name} ${why}`);
      // Every readable value is judged by what it holds, compared with a fresh instance of the
      // same factory, however the pipeline spelt its name; only a write-only property, whose
      // value cannot be read, is judged by the pipeline's text.
      if (ur) {
        if (cls !== 'safe') throw refuse('could not be read back, so the server cannot check it');
      } else if (wo) {
        if (cls !== 'safe' && assigns(line, name)) throw refuse('is write-only, so the server cannot check it, and the pipeline sets it');
      } else if (cls === 'file') {
        if (typeof v === 'string') insideWorkdir(p, v, `${el.factory} ${name}`);
      } else if (cls === 'generated') {
        if (!d && !(typeof v === 'string' && isGenerated(v, tmpdir))) throw refuse('is the element\'s own and refused when set');
      } else if (d || cls === 'safe' || (cls === null && (kind === 'scalar' || kind === 'enum'))) {
        continue;
      } else if (cls === 'refused') {
        throw refuse('is refused when set');
      } else if (cls === 'outward') {
        throw refuse('is outward and not one the server checks');
      } else {
        throw refuse(`is an unclassified ${kind} value`);
      }
    }
  }
  if (bridgeEnds === 0) throw new CapError('a launched pipeline starts or ends at a bridge: fdsrc fd=0 with stdin on a bridge, or fdsink fd=1 with stdout on a bridge');
}

/** @brief The `gst-launch-1.0` options allowed: end on EOS and quiet. Every other option is refused. */
export const GST_LAUNCH_OPTIONS: readonly string[] = Object.freeze(['-e', '-q']);

/**
 * @brief Split gst-launch-1.0 arguments into the leading options and the pipeline: the exact
 * arguments the parser is given, the one text every rule reads. gst-launch-1.0 takes an option
 * wherever it stands, so an option anywhere but in front is refused, as is any option but
 * {@link GST_LAUNCH_OPTIONS}.
 * @throws {CapError} naming the option
 */
export function splitGstArgs(args: readonly string[]): { options: readonly string[]; pipeline: readonly string[] } {
  let lead = 0;
  while (lead < args.length && args[lead].startsWith('-')) lead++;
  const options = args.slice(0, lead);
  for (const o of options) if (!GST_LAUNCH_OPTIONS.includes(o)) throw new CapError(`gst-launch-1.0 option ${o} is refused; the options allowed are ${GST_LAUNCH_OPTIONS.join(' ')}`);
  const pipeline = args.slice(lead);
  const late = pipeline.find((a) => a.startsWith('-'));
  if (late !== undefined) throw new CapError(`gst-launch-1.0 argument ${JSON.stringify(late)} reads as an option; options go in front of the pipeline, and a value starting with - is written glued (name=-1)`);
  return { options, pipeline };
}

/**
 * @brief Refuse what a pipeline's text can set that no element reports: a child property
 * (`child::name=`) and a preset (`@preset=`, glued to its element or not).
 * @param line the pipeline, exactly the arguments the parser gets, joined by spaces
 * @throws {CapError} naming the rule
 */
export function refuseText(line: string): void {
  if (line.includes('::')) throw new CapError('a child property (`child::name=`) is refused: it sets what the checker cannot see');
  if (/@\s*preset\s*=/i.test(line)) throw new CapError('a preset (`@preset=`) is refused: it sets what the checker cannot see');
}

/**
 * @brief Whether @p line assigns property @p name: GObject reads `-` and `_` alike (and, before
 * GLib 2.64, `%` too), and the name may follow any character that cannot be part of a name, or
 * nothing.
 */
function assigns(line: string, name: string): boolean {
  const pattern = name.replace(/[.*+?^$(){}|[\]\\]/g, '\\$&').replace(/[-_]/g, '[-_%]');
  return new RegExp(`(^|[^A-Za-z0-9_-])${pattern}\\s*=`).test(line);
}

/**
 * @brief Whether @p v is the temporary file an element names for itself: `<tmpdir>/qtmux<n>`,
 * where n is a random `%d` (so it may carry a minus sign).
 */
function isGenerated(v: string, tmpdir: string): boolean {
  const dir = tmpdir.length > 1 ? tmpdir.replace(/\/+$/, '') : tmpdir;
  return v.startsWith(`${dir}/qtmux`) && /^-?[0-9]+$/.test(v.slice(dir.length + 6));
}
