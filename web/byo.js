'use strict';
// Play from the player's own copy, for a server that has no game folder: the files they pick on the title card give the
// guest images (web/boot.js) and answer every /game and /movies request (web/io.js). Nothing is uploaded.
// image name -> [base the build was lifted at, SHA-1 of the file at that base]. Another edition or a patched file is
// refused here by name instead of crashing later.
const BYO_IMAGES = {
  'mafia2.exe': [0x00400000, '4f14c69e9e9b6fd98ba8feacf0102486ae3465c0'],
  'PhysXCore.dll': [0x10000000, '0b70b5564c9abbf60e7c2593f0ce98333fc043df'],
  'PhysXLoader.dll': [0x10400000, 'f27a2125c6c0a8e17532fd10ccd51960f91aad39'],
  'NxCooking.dll': [0x10500000, 'd014a95c8892ee905da56bd54bbb5adeff7c3337'],
  'APEX_release.dll': [0x10600000, 'e956a7574ad5f653de229eaf7a1a171b34e650ef'],
  'APEX_Clothing.dll': [0x10700000, 'f2d0d06af2050c339f9af1b2fb3f29316e1f5972'],
  'APEX_Destructible.dll': [0x10800000, '26f03de04b4e0164d56116a394658c92f8864a70'],
  'APEX_Emitter.dll': [0x10900000, 'e50804eeafd49760d594d345c4c4bfed92fc4ed6'],
  'APEX_IOFX.dll': [0x10a00000, '4f8c17d2a5754093aed656037035d995f8e51ce5'],
  'APEX_Particles.dll': [0x10b00000, '33737c9c90af934c437bd6724426c4faa6ecb26b'],
};
const BYO_SKIP = ['pc/dlcs/cnt_betrayal_of_jimmy/', 'pc/dlcs/cnt_jimmys_vendetta/', 'pc/dlcs/cnt_joes_adventures/'];

// PE base relocations (IMAGE_REL_BASED_HIGHLOW): what the build did to the DLLs that share the base 0x10000000.
function peRebase(bytes, base) {
  const d = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const pe = d.getUint32(0x3c, true), opt = pe + 24, delta = (base - d.getUint32(opt + 28, true)) >>> 0;
  if (!delta) return bytes;
  const sections = d.getUint16(pe + 6, true), table = opt + d.getUint16(pe + 20, true);
  const at = rva => {
    for (let i = 0; i < sections; i++) {
      const s = table + 40 * i, va = d.getUint32(s + 12, true), raw = d.getUint32(s + 16, true);
      if (rva >= va && rva < va + raw) return d.getUint32(s + 20, true) + rva - va;
    }
    throw Error('bad PE relocation');
  };
  const rva = d.getUint32(opt + 96 + 40, true), size = d.getUint32(opt + 96 + 44, true);
  for (let p = at(rva), end = p + size; p < end;) {
    const page = d.getUint32(p, true), len = d.getUint32(p + 4, true);
    if (!len) break;
    for (let q = p + 8; q < p + len; q += 2) {
      const e = d.getUint16(q, true);
      if (e >> 12 !== 3) continue;
      const f = at(page + (e & 0xfff));
      d.setUint32(f, (d.getUint32(f, true) + delta) >>> 0, true);
    }
    p += len;
  }
  d.setUint32(opt + 28, base, true);
  return bytes;
}

// files: File objects from a folder or file picker. -> {images: {name: bytes}, io: {listing, files}, missing: [names]}
async function byoIndex(files) {
  const path = f => f.webkitRelativePath || f.name;
  const exe = files.find(f => /(^|\/)pc\/mafia2\.exe$/i.test(path(f)));
  const root = exe ? path(exe).slice(0, -'pc/mafia2.exe'.length) : null;
  const io = new Map(), listing = [], byName = new Map();
  const add = (url, rel, file) => { if (!io.has(url)) listing.push([rel, file.size]); io.set(url, file); };
  for (const f of files) {
    const p = path(f), name = p.slice(p.lastIndexOf('/') + 1).toLowerCase();
    if (!byName.has(name)) byName.set(name, []);
    byName.get(name).push(f);
    if (name.endsWith('.bkm')) io.set('/movies/' + name, f);
    else if (root !== null && p.startsWith(root)) {
      const rel = p.slice(root.length), low = rel.toLowerCase();
      if (!BYO_SKIP.some(x => low.startsWith(x))) add('/game/' + low, rel, f);
    }
  }
  const images = {}, found = {}, missing = [];
  for (const [name, [base, sha1]] of Object.entries(BYO_IMAGES)) {
    // A PhysX install holds several engine versions under the same names: take the one that matches.
    for (const f of byName.get(name.toLowerCase()) || []) {
      try {
        const bytes = peRebase(new Uint8Array(await f.arrayBuffer()), base);
        const hex = Array.from(new Uint8Array(await crypto.subtle.digest('SHA-1', bytes)), b => b.toString(16).padStart(2, '0')).join('');
        if (hex === sha1) { images[name] = bytes; found[name] = f; break; }
      } catch {}
    }
    if (!images[name]) missing.push(name);
  }
  // The game loads PhysX from an installed System Software folder; PhysXCooking is answered by the lifted NxCooking.
  const cooking = (byName.get('physxcooking.dll') || [])[0] || found['NxCooking.dll'];
  for (const [name, file] of [['PhysXCore.dll', found['PhysXCore.dll']], ['PhysXCooking.dll', cooking]])
    if (file) add('/game/_physx/engine/v2.8.3/' + name.toLowerCase(), '_physx/Engine/v2.8.3/' + name, file);
  listing.sort((a, b) => a[0].toLowerCase() < b[0].toLowerCase() ? -1 : 1);
  return { images, io: { listing: JSON.stringify(listing), files: io }, missing };
}

// Asks on the title card until every image is there; resolves to byoIndex's answer.
function byoPick(card) {
  const box = document.createElement('div');
  box.id = 'byo';
  box.innerHTML = `<p>Choose the folder of your own GOG copy of Mafia II. Its files stay on this computer.</p>
    <button class="cta" type="button" data-pick="folder">Choose game folder</button>
    <button type="button" data-pick="extra" hidden>Add missing files</button>
    <p role="status" aria-live="polite"></p>
    <input type="file" data-in="folder" webkitdirectory hidden><input type="file" data-in="extra" multiple hidden>`;
  const q = s => box.querySelector(s), status = q('[role=status]');
  for (const type of ['click', 'pointerdown']) box.addEventListener(type, e => e.stopPropagation());
  for (const kind of ['folder', 'extra']) q(`[data-pick=${kind}]`).addEventListener('click', () => q(`[data-in=${kind}]`).click());
  card.querySelector('.stack').append(box);
  card.classList.add('byo');
  const picked = [];
  return new Promise(resolve => {
    for (const kind of ['folder', 'extra']) q(`[data-in=${kind}]`).addEventListener('change', async e => {
      const files = Array.from(e.target.files);
      if (!files.length) return;
      if (kind === 'folder') picked.length = 0;
      for (const f of files) picked.push(f);
      status.textContent = 'Checking files';
      const found = await byoIndex(picked);
      if (!found.missing.length) { box.remove(); card.classList.remove('byo'); return resolve(found); }
      status.textContent = found.missing.includes('mafia2.exe')
        ? 'No GOG mafia2.exe in that folder. Choose the folder that contains "pc". Other editions do not work yet.'
        : 'Still missing: ' + found.missing.join(', ') + '. PhysXCore.dll comes with NVIDIA PhysX System Software 2.8.3.';
      q('[data-pick=extra]').hidden = found.missing.includes('mafia2.exe');
    });
  });
}
if (typeof module !== 'undefined') module.exports = { BYO_IMAGES, peRebase, byoIndex };
