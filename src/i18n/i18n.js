"use strict";
// Interface texts: one JSON file per language in locales/, English is the default and the fallback.
const fs = require("fs");
const path = require("path");

const DEFAULT_DIR = path.join(__dirname, "..", "..", "locales");
const FALLBACK = "en";

function loadLocales(dir = DEFAULT_DIR) {
  const locales = {};
  for (const f of fs.readdirSync(dir)) {
    if (f.endsWith(".json")) locales[f.slice(0, -5)] = JSON.parse(fs.readFileSync(path.join(dir, f), "utf8"));
  }
  if (!locales[FALLBACK]) throw new Error("missing " + FALLBACK + ".json in " + dir);
  return locales;
}

/** Maps an OS locale ("fr-FR", "pt_PT", "zh-Hans-CN") to one of ours by its base language; anything else is English. */
function pickLanguage(osLocale, available) {
  const base = String(osLocale || "").toLowerCase().replace("_", "-").split("-")[0];
  return available.find((a) => a.toLowerCase().split("-")[0] === base) || FALLBACK;
}

/** Translator for one language: t("preset.balanced.name"), with {name} placeholders. */
function translator(locales, lang) {
  const table = locales[lang] || {};
  const fallback = locales[FALLBACK];
  return (key, vars) => {
    let s = key in table ? table[key] : key in fallback ? fallback[key] : key;
    if (vars) for (const [k, v] of Object.entries(vars)) s = s.split("{" + k + "}").join(String(v));
    return s;
  };
}

/** Keys present in English but missing in another language (empty arrays when complete). */
function missingKeys(locales) {
  const base = Object.keys(locales[FALLBACK]);
  const out = {};
  for (const [lang, table] of Object.entries(locales)) out[lang] = base.filter((k) => !(k in table));
  return out;
}

module.exports = { loadLocales, pickLanguage, translator, missingKeys, FALLBACK };
