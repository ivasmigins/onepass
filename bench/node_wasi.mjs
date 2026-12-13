// Run a WASI command module under V8 (node:wasi). Optional env:
//   COMPILE_ONLY=1   only compile (new WebAssembly.Module) and print the time in ms
import { readFileSync } from 'node:fs';
import { WASI } from 'node:wasi';
import { argv, env, exit } from 'node:process';
const file = argv[2];
const bytes = readFileSync(file);
const t0 = performance.now();
const mod = new WebAssembly.Module(bytes);
const t1 = performance.now();
if (env.COMPILE_ONLY) { console.log(JSON.stringify({ compile_ms: t1 - t0 })); exit(0); }
const wasi = new WASI({ version: 'preview1', args: [file, ...argv.slice(3)], env: {}, returnOnExit: true });
const inst = new WebAssembly.Instance(mod, { wasi_snapshot_preview1: wasi.wasiImport });
const code = wasi.start(inst);
exit(code);
