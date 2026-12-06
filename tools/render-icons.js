// Renders assets/logo.svg (and logo-small.svg for 16-24 px) to PNG files and a Windows .ico.
// Run with a plain Electron runtime:  electron.exe tools/render-icons.js
// Output: assets/newlink.ico, assets/icon-<size>.png, and assets/icon-tile-256.png from logo-tile.svg
const { app, BrowserWindow } = require("electron");
const fs = require("fs");
const path = require("path");

const repo = path.join(__dirname, "..");
const ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256];
const PNG_SIZES = [32, 64, 128, 256, 512];

/** ICO container with PNG-compressed images (supported since Windows Vista). */
function buildIco(images) {
  const header = Buffer.alloc(6);
  header.writeUInt16LE(0, 0); header.writeUInt16LE(1, 2); header.writeUInt16LE(images.length, 4);
  const dir = Buffer.alloc(16 * images.length);
  let offset = 6 + dir.length;
  images.forEach((img, i) => {
    const o = i * 16;
    dir.writeUInt8(img.size >= 256 ? 0 : img.size, o);
    dir.writeUInt8(img.size >= 256 ? 0 : img.size, o + 1);
    dir.writeUInt8(0, o + 2); dir.writeUInt8(0, o + 3);
    dir.writeUInt16LE(1, o + 4); dir.writeUInt16LE(32, o + 6);
    dir.writeUInt32LE(img.png.length, o + 8); dir.writeUInt32LE(offset, o + 12);
    offset += img.png.length;
  });
  return Buffer.concat([header, dir, ...images.map((i) => i.png)]);
}

app.whenReady().then(async () => {
  const win = new BrowserWindow({ show: false, webPreferences: { offscreen: true } });
  await win.loadURL("data:text/html,<canvas id=c></canvas>");
  const render = (svgFile, size) => win.webContents.executeJavaScript(`(async () => {
    const img = new Image();
    img.src = "data:image/svg+xml;base64," + ${JSON.stringify(fs.readFileSync(svgFile).toString("base64"))};
    await img.decode();
    const c = document.getElementById("c"); c.width = c.height = ${size};
    const g = c.getContext("2d"); g.clearRect(0, 0, ${size}, ${size}); g.imageSmoothingQuality = "high";
    g.drawImage(img, 0, 0, ${size}, ${size});
    return c.toDataURL("image/png").split(",")[1];
  })()`).then((b64) => Buffer.from(b64, "base64"));

  const big = path.join(repo, "assets", "logo.svg"), small = path.join(repo, "assets", "logo-small.svg");
  const images = [];
  for (const size of ICO_SIZES) images.push({ size, png: await render(size <= 24 ? small : big, size) });
  fs.writeFileSync(path.join(repo, "assets", "newlink.ico"), buildIco(images));
  for (const size of PNG_SIZES) fs.writeFileSync(path.join(repo, "assets", `icon-${size}.png`), await render(big, size));
  // Headset app launcher icon (stream/headset/build.ps1): the logo on a square tile.
  fs.writeFileSync(path.join(repo, "assets", "icon-tile-256.png"), await render(path.join(repo, "assets", "logo-tile.svg"), 256));
  console.log("icons written");
  app.quit();
});
