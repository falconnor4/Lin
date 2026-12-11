// web/run.mjs: run a Lin program on the WebAssembly build, from node -- how the web build is tested.
//   node web/run.mjs <dist-dir> <file.lin> [more lin arguments]
// The program (and any file it loads by a relative path) is copied into the module's file system.
// LIN_WEB_MT=1 runs the threaded engine (lin-mt.js); LINDEN_* settings pass through, and a frame the game writes
// headless (LINDEN_PPM) is copied out to the same path here.
import { readFileSync, writeFileSync, existsSync } from 'node:fs';
import { resolve, dirname, relative } from 'node:path';
import { pathToFileURL } from 'node:url';
const [dist, file, ...rest] = process.argv.slice(2);
if (!dist || !file) { console.error('usage: node web/run.mjs <dist-dir> <file.lin> [args]'); process.exit(2); }
const engine = process.env.LIN_WEB_MT === '1' ? 'lin-mt.js' : 'lin.js';
const createLin = (await import(pathToFileURL(resolve(dist, engine)).href)).default;
const lin = await createLin({ print: (s) => process.stdout.write(s + '\n'), printErr: (s) => process.stderr.write(s + '\n'), locateFile: (p) => resolve(dist, p),
  // (the engine's settings, LIN_*, from this process's environment: a module has an environment of its own)
  preRun: [(m) => { for (const [k, v] of Object.entries(process.env)) if (k.startsWith('LIN_') || k.startsWith('LINDEN_')) m.ENV[k] = v; }] });
// the program at the same relative path, and the files beside it (a `(load "x.lin")` of a neighbour)
const rel = relative(process.cwd(), resolve(file)), dir = dirname(rel);
const mk = (d) => { let p = ''; for (const part of d.split('/')) { if (!part || part === '.') continue; p += '/' + part; try { lin.FS.mkdir(p); } catch {} } };
mk(dir);
lin.FS.writeFile('/' + rel, readFileSync(file));
lin.FS.chdir('/');
let code = 0;
try { code = lin.callMain([...rest, rel]); } catch (e) { if (e && e.name === 'ExitStatus') code = e.status; else { process.stderr.write(String(e && e.stack || e) + '\n'); code = 1; } }
// A Linden game in the browser build does not loop: it shows a frame and yields, and the page resumes it once per
// animation frame (web/linden.html).  So here, as there: LINDEN_FRAMES=n resumes it n - 1 more times, timing each,
// and LINDEN_PPM gets the last frame read from the framebuffer -- the pixels the page would draw.
const frames = +(process.env.LINDEN_FRAMES || 0), ppm = process.env.LINDEN_PPM;
// A game that stops before the frames asked is a failure (exit status 3), unless LINDEN_MAY_END=1: what a page shows
// as "the game ended" -- natively the same game would have run on (LINDEN_FRAMES ends it there, not the game).
if (frames > 0 && lin._linden_w && lin._linden_w()) {
  let ms = 0, n = 0, ended = false;
  for (let f = 1; f < frames; f++) {
    lin._linden_input(0, 0, 0, 0);
    const t0 = performance.now(), alive = lin._lin_resume(); ms += performance.now() - t0; n++;
    if (!alive) { ended = f < frames - 1; break; }   // (the engine, told LINDEN_FRAMES too, may end it on the last)
  }
  if (n) process.stderr.write(`run.mjs: ${(ms / n).toFixed(1)} ms of Lin per frame over ${n} frames (${engine})\n`);
  if (ended && process.env.LINDEN_MAY_END !== '1') { process.stderr.write(`run.mjs: the game ended at frame ${n + 1} of ${frames}\n`); code = code || 3; }
  if (ppm) {
    const w = lin._linden_w(), h = lin._linden_h(), px = new Uint32Array(lin.wasmMemory.buffer, lin._linden_fb() >>> 0, w * h);   // (a pointer past 2 GB comes back signed)
    const out = Buffer.alloc(w * h * 3);
    for (let i = 0; i < w * h; i++) { out[3 * i] = px[i] >> 16 & 255; out[3 * i + 1] = px[i] >> 8 & 255; out[3 * i + 2] = px[i] & 255; }
    writeFileSync(ppm, Buffer.concat([Buffer.from(`P6\n${w} ${h}\n255\n`), out]));
  }
} else if (ppm && !ppm.includes('%')) { try { writeFileSync(ppm, lin.FS.readFile(ppm.startsWith('/') ? ppm : '/' + ppm)); } catch {} }
process.exit(code || 0);
