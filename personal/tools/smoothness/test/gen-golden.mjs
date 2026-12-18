// node test/gen-golden.mjs: rewrites golden.json from jlsmooth-page.html.
import { writeFileSync } from 'node:fs';
import { loadCore, goldenFromPage } from './page-core.mjs';

const out = new URL('../golden.json', import.meta.url);
writeFileSync(out, JSON.stringify(goldenFromPage(loadCore()), null, 2) + '\n');
console.log('wrote', out.pathname);
