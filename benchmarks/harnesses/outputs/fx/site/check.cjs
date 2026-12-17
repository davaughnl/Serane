// Optional browser smoke test: requires playwright-core and an installed Chrome.
const { chromium } = require('playwright-core');
const { pathToFileURL } = require('node:url');
const assert = require('node:assert/strict');

async function check() {
  const browser = await chromium.launch({ channel: 'chrome' });
  try {
    const page = await browser.newPage();
    page.setDefaultTimeout(4000);
    const errors = [];
    page.on('pageerror', (error) => errors.push(error));
    const url = pathToFileURL(`${__dirname}/index.html`).href;
    await page.goto(url);
    await page.waitForSelector('.hero');
    const pages = await page.locator('#drawer a').evaluateAll((links) => links.map((a) => a.hash));
    assert.ok(pages.length >= 10);
    for (const width of [1440, 1024, 768, 390, 320]) {
      await page.setViewportSize({ width, height: 900 });
      for (const hash of ['', ...pages]) {
        await page.goto(url + hash);
        await page.waitForSelector(hash ? `#drawer a[aria-current][href="${hash}"]` : '.hero', {
          state: 'attached',
        });
        assert.ok(
          await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth),
          `${hash} overflow at ${width}`,
        );
        const links = await page
          .locator('main a')
          .evaluateAll((anchors) => anchors.map((a) => a.hash.split('/')[0]));
        for (const link of links) assert.ok(pages.includes(link), link);
        if (process.env.SCREEN_DIR && ['', '#library'].includes(hash)) {
          await page.screenshot({ path: `${process.env.SCREEN_DIR}/${width}${hash}.png` });
        }
      }
    }
    await page.goto(url);
    await page.click('[data-tab="1"]');
    assert.match(await page.textContent('pre'), /createPikachu/);
    await page.click('.copy');
    await page.waitForFunction(() =>
      /Copied|Selected/.test(document.querySelector('.copy').textContent),
    );
    await page.click('.menu');
    await page.click('#drawer a[href="#cli"]');
    await page.waitForSelector('article');
    await page.click('.search');
    await page.fill('input', 'onPermission');
    await page.press('input', 'Enter');
    await page.waitForURL((url) => url.hash === '#permissions');
    await page.waitForSelector('#drawer a[aria-current][href="#permissions"]', {
      state: 'attached',
    });
    assert.deepEqual(errors, []);
    console.log(
      `${pages.length + 1} pages at 5 sizes; links, tabs, copy, navigation and search passed`,
    );
  } finally {
    await browser.close();
  }
}
check().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
