/*
 * Vacuula ESP32 flasher, vendor files
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Makes the two library files the page imports, from the exact versions
 * in package.json (and package-lock.json once it exists):
 *
 *   vendor/esptool.js  esptool-js, copied as published (its bundle.js
 *                      already has its own dependencies inside)
 *   vendor/x509.js     @peculiar/x509 and what it needs, bundled into one
 *                      file by esbuild, with the reflect-metadata polyfill
 *                      the library asks for
 *
 * and copies the licence of every package that ends up in either file to
 * vendor/licenses/. Run it with:
 *
 *   npm install     (npm ci, once package-lock.json exists)
 *   npm run vendor
 */
import { copyFileSync, existsSync, mkdirSync, readFileSync, readdirSync, rmSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import * as esbuild from "esbuild";

const here = dirname(fileURLToPath(import.meta.url));
const modules = join(here, "node_modules");
const vendor = join(here, "vendor");
const licenses = join(vendor, "licenses");

// esptool-js's bundle.js has these inside it (its package.json dependencies)
const INSIDE_ESPTOOL = ["esptool-js", "pako", "atob-lite", "esp-flasher-stub"];

function version(name) {
  return JSON.parse(readFileSync(join(modules, name, "package.json"), "utf8")).version;
}

/** Copy a package's licence file to vendor/licenses/<name>.txt. */
function copyLicense(name) {
  const folder = join(modules, name);
  const file = readdirSync(folder).find((entry) => /^(licen[cs]e|copying)(\.|$)/i.test(entry));
  if (!file) throw new Error(`${name} has no licence file; check its terms before using it`);
  copyFileSync(join(folder, file), join(licenses, `${name.replace("/", "__")}.txt`));
}

/** The package an input file belongs to, from its path under node_modules. */
function packageOf(path) {
  const match = path.match(/node_modules\/((?:@[^/]+\/)?[^/]+)\//);
  return match ? match[1] : null;
}

rmSync(licenses, { recursive: true, force: true });
mkdirSync(licenses, { recursive: true });

// esptool-js, as published
copyFileSync(join(modules, "esptool-js", "bundle.js"), join(vendor, "esptool.js"));
for (const name of INSIDE_ESPTOOL) {
  if (existsSync(join(modules, name))) copyLicense(name);
}

// @peculiar/x509 and its dependencies, in one file
const result = await esbuild.build({
  stdin: {
    contents: 'import "reflect-metadata";\nexport * from "@peculiar/x509";\n',
    resolveDir: here,
    sourcefile: "x509-entry.js",
  },
  bundle: true,
  format: "esm",
  platform: "browser",
  target: "es2022",
  minify: true,
  legalComments: "none", // the licences are in vendor/licenses/ instead
  metafile: true,
  outfile: join(vendor, "x509.js"),
});
const bundled = new Set(Object.keys(result.metafile.inputs).map(packageOf).filter(Boolean));
for (const name of bundled) copyLicense(name);

console.log(`vendor/esptool.js  esptool-js ${version("esptool-js")}`);
console.log(`vendor/x509.js     @peculiar/x509 ${version("@peculiar/x509")}, with ${[...bundled].sort().join(", ")}`);
console.log(`vendor/licenses/   ${readdirSync(licenses).length} licence files`);
