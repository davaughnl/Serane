import test from 'node:test'
import assert from 'node:assert/strict'
import { chromium } from 'playwright-core'
import { createServer } from 'vite'
import { readdir } from 'node:fs/promises'

test('docs, navigation, layout, search and clipboard', async t => {
  const server = await createServer({ server: { host: '127.0.0.1', port: 0 } })
  await server.listen()
  t.after(() => server.close())
  const browser = await chromium.launch(process.env.CHROME_BIN
    ? { executablePath: process.env.CHROME_BIN } : { channel: 'chrome' })
  t.after(() => browser.close())
  const page = await browser.newPage({ baseURL: server.resolvedUrls.local[0],
    permissions: ['clipboard-read', 'clipboard-write'] })
  page.setDefaultTimeout(4000)
  const errors = []
  page.on('pageerror', e => errors.push(e.message))
  const routes = (await readdir('pages')).map(name => `/docs/${name.slice(0, -3)}`)
  const links = new Set()
  for (const path of ['/', ...routes]) {
    await page.goto(path)
    await page.waitForSelector('h1')
    assert.doesNotMatch(await page.innerText('h1'), /not found/i)
    for (const url of await page.locator('a[href^="/"]').evaluateAll(nodes => nodes.map(a => a.pathname))) {
      links.add(url)
    }
    for (const width of [1280, 375]) {
      await page.setViewportSize({ width, height: 800 })
      assert.equal(await page.evaluate(() => document.body.scrollWidth), width, `${path} at ${width}`)
    }
  }
  assert.deepEqual(links, new Set(['/', ...routes]))
  await page.goto('/')
  await page.locator('.copy').first().click()
  assert.equal(await page.evaluate(() => navigator.clipboard.readText()), 'pikachu "Explain this codebase"')
  await page.click('.menu')
  await page.click('nav a[href="/docs/cli"]')
  await page.click('.theme')
  await page.keyboard.press('Control+k')
  await page.fill('dialog input', 'application tools')
  await page.keyboard.press('Enter')
  await page.waitForURL('**/docs/tools')
  assert.equal(await page.getAttribute('html', 'data-theme'), 'dark')
  assert.deepEqual(errors, [])
})
