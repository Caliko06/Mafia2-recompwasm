// The black book: in-game cheats, opened with the "Cheats" button, a key the player picks (F1, or ` until they pick one) or
// both sticks clicked on a pad. Other modules open it with rnCheats {open, close, toggle, getKey, setKey, resetKey}. Every entry is a chunk for
// the engine's own Lua VM (host/lua_host.inc), so the game's scripts do the work, not memory pokes.
'use strict';
(() => {
  const PLAYER = 'local p=game.game:GetActivePlayer() if not p then return "!Start playing first" end ';
  // Ids read off the HUD icon and magazine of each InventoryAddWeapon(id) in free ride, 2026-12-14.
  const WEAPONS = [[2, 'Snub revolver'], [6, 'Magnum revolver'], [3, 'Mauser C96'], [4, 'Colt 1911'], [5, 'Colt 1911, long magazine'], [8, 'Pump shotgun'], [9, 'Grease gun'], [10, 'MP 40'], [11, 'Thompson, drum'], [12, 'Thompson M1A1'], [13, 'Beretta 38A'], [14, 'MG 42'], [15, 'M1 Garand'], [17, 'Kar98k'], [16, 'Stick grenades'], [21, 'Molotovs']];
  const CAR = PLAYER + 'local c=p:GetOwner() if not c or not c.GetActualFuel then return "!Get in a car first" end ';
  const FPV = 'local cam,inCar=game.cameramanager:GetPlayerMainCamera(0),p:GetOwner()~=nil local want=inCar and rnEyesCar or rnEyesFoot '
    + 'if want and not rnFPV then cam:EnableFPV(p,true) rnFPV=true elseif not want and rnFPV then cam:EnableFPV(p,false) rnFPV=nil end '
    + 'local hide=not inCar and rnEyesFoot and true or false if hide~=rnFPVHide then pcall(function() p:ShowModel(not hide) end) rnFPVHide=hide end ';
  const PAINT = [['Cherry red', '150,12,14'], ['Midnight black', '8,8,9'], ['Cream', '214,200,160'], ['Racing green', '14,62,38'], ['Royal blue', '18,38,110'], ['Canary yellow', '214,160,20']];
  // Weather presets are per season: a summer sky over the snow city renders the ground black, so only the season that
  // is loaded is offered (chapters 2-5 and free ride parts 4-6 are winter; GameDirector.lua, FreerideScript.lua).
  const SKY = 'local d=game.datastore local m,q=d:GetNumber("missionNumber"),d:GetNumber("missionPart") local winter=(m>=2 and m<=5) or (m==0 and q>=4) ';
  const sky = (id, label, summer, winter) => ({ id, label, hint: summer && winter ? '' : summer ? 'Summer chapters' : 'Winter chapters', raw: 1,
    run: `${SKY} local t=winter and ${winter ? `"${winter}"` : 'nil'} or not winter and ${summer ? `"${summer}"` : 'nil'} if not t then return "!Wrong season for that" end game.gfx:SetWeatherTemplate(t) return "${label}"` });
  const BUSY = { cars: 192, ped: 2.5, park: 0.9 }, busySaved = {};
  function busyMem(on) {
    const M = globalThis.rnModule; if (!M?.HEAPU8) return;
    const f = new Float32Array(M.HEAPU8.buffer), P = 0x1cbff50 >> 2, K = 0x1aa9390 >> 2;
    if (on) { if (f[P] !== Math.fround(BUSY.ped)) busySaved.ped = f[P]; if (f[K] !== Math.fround(BUSY.park)) busySaved.park = f[K]; f[P] = BUSY.ped; f[K] = BUSY.park; }
    else { if (busySaved.ped !== undefined) f[P] = busySaved.ped; if (busySaved.park !== undefined) f[K] = busySaved.park; }
  }
  const ride = (n, label, hint) => ({ id: 'free' + n, label, hint, jump: 'free.' + n });
  // Places and outfits are the developers' own test tables (sds/missionscript/test_case.sds, testMain.lua), moved the way
  // that script does it: 0.3 m above the spot, with ChangePlayerModel(name, -1).
  const go = (label, x, y, z) => ({ id: 'go' + label, label, hint: 'Go there now', run: `if p:GetOwner() then return "!Step out of the car first" end p:SetPos(Math:newVector(${x},${y},${z + 0.3})) return "${label}"` });
  const wear = (label, model, hint = '') => ({ id: 'wear' + model, label, hint, run: `if p:GetOwner() then return "!Step out of the car first" end game.game:ChangePlayerModel("${model}",-1) return "${label}"` });
  const pages = globalThis.rnCheatPages = [
    { name: 'Vito', items: [
      { id: 'god', label: 'Untouchable', hint: 'Nothing hurts Vito', toggle: 1, on: 'p:SetDemigod(true) p.invulnerability=true', off: 'p:SetDemigod(false) p.invulnerability=false' },
      { id: 'ammo', label: 'Bottomless magazines', hint: 'Ammunition never runs out', toggle: 1, on: 'p:InventorySetUnlimitedAmmo(true)', off: 'p:InventorySetUnlimitedAmmo(false)' },
      { id: 'cops', label: 'The chief is a friend', hint: 'No police on the streets', toggle: 1, on: 'game.traffic:SetPolice(false) game.traffic:DespawnPolice()', off: 'game.traffic:SetPolice(true)', keep: 'game.traffic:SetPolice(false)' },
      { id: 'eyes', label: "Vito's eyes", hint: 'First-person view on foot (hides body so hands stay clear)', toggle: 1, on: 'rnEyesFoot=true ' + FPV, keep: 'rnEyesFoot=true ' + FPV, off: 'rnEyesFoot=nil ' + FPV },
      { id: 'heal', label: 'Patch me up', hint: 'Full health now', run: 'p.health=p.healthmax return "Good as new"' },
      { id: 'cash', label: 'An envelope from Eddie', hint: 'Adds $1,000', run: 'p:InventoryAddMoney(100000) return "$1,000 in your pocket"' },
    ] },
    { name: 'Arsenal', items: [
      { id: 'all', label: 'The whole trunk', hint: 'Every weapon, loaded', run: `for _,w in ipairs{${WEAPONS.map(w => w[0])}} do pcall(function() p:InventoryAddWeapon(w,200) end) end return "Fully loaded"` },
      ...WEAPONS.map(([n, label]) => ({ id: 'w' + n, label, hint: 'With 200 rounds', run: `p:InventoryAddWeapon(${n},200) return "${label}"` })),
    ] },
    { name: 'Car', items: [
      { id: 'tank', label: 'Built like a tank', hint: 'Never breaks, never runs dry', toggle: 1, car: 1, on: 'c:Repair() c:SetMotorDamage(0) c:SetActualFuel(c:GetFuelTankCapacity()) c:DisableExplosion(true)', off: 'c:DisableExplosion(false)' },
      // Driver's eyes: the engine's own first-person camera (C_GameCameraMafia:EnableFPV, binding 0xb38e00 -> 0xb2b320 pushes
      // camera mode 0x79 on the human; false pops it via 0x1082b30). Walking has its own switch (Vito page).
      { id: 'fpv', label: "Driver's eyes", hint: 'Drive from behind the wheel, in first person', toggle: 1, on: 'rnEyesCar=true ' + FPV, keep: 'rnEyesCar=true ' + FPV, off: 'rnEyesCar=nil ' + FPV },
      { id: 'valet', label: 'Valet', hint: 'Parks the nearest free car at your door. Q to break in', near: 18, radius: 400, maxLen: 7.5, run: 'if mine then return "!You already have a car" end local car for _,x in ipairs(E) do if x.e:GetEngineRotations()==0 then car=x.e break end end if not car then return "!No parked car around" end local f=car:GetDir() car:SetPos(Math:newVector(o.x+f.y*1.9,o.y-f.x*1.9,o.z+0.5)) car:Unlock() car:UnlockEntryPoints() car:UnlockPlayerEntryPoints() return "Your car, sir"' },
      { id: 'fix', label: 'Good as new', hint: 'Repair, wash and refuel', car: 1, run: 'c:RepairAndClear() c:SetActualFuel(c:GetFuelTankCapacity()) return "Not a scratch on it"' },
      { id: 'tune', label: 'Race tuning', hint: 'Best engine the garage can build', car: 1, run: 'c:SetActualTuningTable(3) return "Hold on to the wheel"' },
      ...PAINT.map(([label, rgb], i) => ({ id: 'paint' + i, label, hint: 'Respray', car: 1, run: `c:SetColor(${rgb},${rgb}) return "${label}"` })),
    ] },
    { name: 'City', items: [
      // Busy streets: SetNumCars only grows the traffic pool (0xa92010, default 128 at .data 0x1aa92ac), and the pedestrian
      // density (0x1cbff50 = config percent * 0.01, written at 0xa4f5d9) and parked-car density (0x1aa9390) are the engine's
      // own knobs, so the same spawners fill the same sidewalks and kerbs, just more of them. Off restores what was there.
      { id: 'busy', label: 'Busy streets', hint: 'More people and cars around you', toggle: 1, raw: 1, mem: busyMem,
        on: `game.traffic:SetNumCars(${BUSY.cars}) return "Busy streets: on"`, off: 'game.traffic:SetNumCars(128) return "Busy streets: off"', keep: `game.traffic:SetNumCars(${BUSY.cars})` },
      sky('day', 'Clear day', 'DTFreeRideDay', 'DTFreeRideDayWinter'), sky('night', 'Night', 'DTFreerideNight', 'DTFreeRideNightSnow'),
      sky('rain', 'Rain', 'DTFreeRideDayRain'), sky('fog', 'Fog', 'DT_RTRfoggy_day_morning'), sky('snow', 'Snowfall', null, 'DTFreeRideDaySnow'),
      sky('dusk', 'Golden hour', 'DT_RTRclear_day_late_afternoon'), sky('storm', 'Rainy night', 'DT_RTRrainy_day_night'),
    ] },
    { name: 'Mayhem', items: [
      { id: 'mob', label: 'Wanted by everyone', hint: 'The whole street comes after Vito', near: 14, run: 'for _,x in ipairs(E) do pcall(function() x.e:Attack(p) end) end return #E.." people want a word"' },
      { id: 'brawl', label: 'Street brawl', hint: 'Passers-by fight each other', near: 14, run: 'for i=1,#E-1,2 do pcall(function() E[i].e:Attack(E[i+1].e) E[i+1].e:Attack(E[i].e) end) end return #E.." people in it"' },
      { id: 'flee', label: 'Clear the street', hint: 'Everybody runs', near: 14, run: 'for _,x in ipairs(E) do pcall(function() x.e:PanicRunAway(p) end) end return #E.." people running"' },
      { id: 'boom', label: 'Car bombs', hint: 'Blows up the cars around, not the closest ones', near: 18, run: 'local n=0 for _,x in ipairs(E) do if x.d>9 and pcall(function() x.e:Explode() end) then n=n+1 end end return n.." cars"' },
      { id: 'drop', label: 'Raining cars', hint: 'Eight cars fall out of the sky', near: 18, radius: 500, run: 'local f,n=p:GetDir(),math.min(8,#E) for i=1,n do pcall(function() E[i].e:SetPos(Math:newVector(o.x+f.x*(10+i*4)+(i%2*5-2.5)*f.y,o.y+f.y*(10+i*4)-(i%2*5-2.5)*f.x,o.z+10+i*3)) end) end return "Look up"' },
    ] },
    { name: 'Travel', items: [
      go('Chinatown', 341.46, 346.31, -18.81), go('Little Italy', 117, 839.93, -19.76), go('Central Park', -326.78, 254.89, 2.07), go("Freddy's Bar", -49.18, 740.62, -21.9),
      go('The port', -351.35, -739.41, -21.75), go('Union Station', -574.25, 1604.28, -16.44), go("Vito's building", 374.26, -290.92, -15.59), go("Harry's gunshop", -1304.81, 1608.69, 1.23),
      go("Giuseppe's shop", -170.38, 526.14, -16.01), go('Mona Lisa', -637.11, 348.19, 1.35), go('Hill of Tara', -1146.52, 1591.11, 6.26), go('Lone Star', -1386.83, 470.9, -22.13),
      go('Five Points', -893.19, 1488.43, -4.81), go('Southport waterfront', -1347.78, -199.65, -20.4), go('The foundry', 1142.86, 1275.18, 0.02), go("Bruski's scrapyard", -139, 1577.7, -23.73),
      go('The church', -44.48, -216.95, -14.44), go('Waterfront pier', 565.07, -512.45, -22.7),
    ] },
    { name: 'Wardrobe', items: [
      wear('Tuxedo', 'VITTUX'), wear('Suit', 'VITSUIT'), wear('Army uniform', 'VITARMY'),
    ] },
    { name: 'Free ride', items: [
      ride(1, 'Summer day', '1951 Empire Bay, clear day. Night, rain and fog: City page'),
      ride(2, 'Summer rain', '1951 Empire Bay in the rain'),
      ride(3, 'Summer night', '1951 Empire Bay after dark'),
      ride(4, 'Winter day', '1945 snow-covered Empire Bay, clear day'),
      ride(5, 'Winter snowfall', '1945 Empire Bay during snowfall'),
      ride(6, 'Winter night', '1945 Empire Bay, snowy night'),
    ] },
  ];

  const css = document.createElement('style');
  css.textContent = `
#book { position:fixed; inset:0 auto 0 0; z-index:42; width:min(440px, 96vw); padding:clamp(20px,6vh,64px) 0 28px; display:flex; flex-direction:column; color:var(--ink);
  background:linear-gradient(90deg, rgba(8,6,5,.94) 0%, rgba(8,6,5,.86) 72%, rgba(8,6,5,0) 100%); font-family:var(--serif); transform:translateX(-24px); opacity:0; visibility:hidden;
  transition:transform 180ms ease-out, opacity 160ms ease-out, visibility 0s 180ms }
#book.open { transform:none; opacity:1; visibility:visible; transition:transform 180ms ease-out, opacity 160ms ease-out }
#book nav { display:flex; gap:18px; padding:0 40px 16px; flex-wrap:wrap; row-gap:8px }
#book nav button { all:unset; cursor:pointer; font-size:18px; white-space:nowrap; color:var(--ink-3); padding-bottom:4px; border-bottom:1px solid transparent }
#book nav button[aria-selected=true] { color:var(--ink); border-color:var(--warn) }
#book ul { list-style:none; margin:0; padding:0 64px 0 40px; overflow:auto; flex:1; scrollbar-width:none }
#book li { display:flex; justify-content:space-between; align-items:baseline; gap:16px; padding:9px 12px; margin:0 -12px; font-size:17px; color:var(--ink-2); cursor:pointer }
#book li[aria-current=true] { color:var(--ink); background:rgba(180,70,58,.26) }
#book li:active { transform:scale(.985) }
#book li span { font-size:14px; font-style:italic; color:var(--ink-2); white-space:nowrap }
#book li.on span { color:#d9a441 }
#book footer { padding:14px 40px 0; min-height:52px; font-size:14px; font-style:italic; color:var(--ink-2) }
#book footer small { display:block; margin-top:6px; font-size:13px; font-style:normal; color:var(--ink-3) }
#book .key { display:flex; align-items:center; gap:8px; padding:10px 40px 0; font-size:14px; color:var(--ink-2) }
#book .key button { all:unset; box-sizing:border-box; cursor:pointer; min-height:28px; padding:0 8px; display:inline-flex; align-items:center; color:var(--ink-2); transition:transform 120ms ease-out }
#book .key button:hover { color:var(--ink) }
#book .key button:active, #cheatsBtn:active { transform:scale(.97) }
#book .key button:disabled { opacity:.4; cursor:default }
#book .key button.now { padding:0 12px; color:var(--ink); border:1px solid var(--line) }
#book .key button.now:hover { border-color:var(--ink) }
#book .key button.now[aria-pressed=true] { border-color:var(--warn); background:rgba(180,70,58,.26); font-style:italic }
#cheatsBtn { position:fixed; z-index:43; left:calc(10px + env(safe-area-inset-left)); top:calc(10px + env(safe-area-inset-top)); min-height:32px; padding:0 14px; border-radius:2px; cursor:pointer;
  font:italic 14px/1 var(--serif); letter-spacing:.04em; color:var(--ink); background:rgba(8,6,5,.62); border:1px solid var(--line); opacity:.7; transition:opacity 160ms ease-out, transform 120ms ease-out }
#cheatsBtn:hover { opacity:1; border-color:var(--ink) }
body:has(#fbBtn) #cheatsBtn { left:calc(112px + env(safe-area-inset-left)) }   /* beside Feedback (web/feedback.js) */
/* Only over the game: not while booting, on the title or error card, with the book open, or while the mouse is captured. */
html.booting #cheatsBtn, #card:not([data-state=gone]):not([data-state=ready]) ~ #cheatsBtn, #book.open ~ #cheatsBtn, #cheatsBtn.locked, body.nohud #cheatsBtn { display:none }
@media (pointer: coarse) { body #cheatsBtn, body:has(#fbBtn) #cheatsBtn { left:calc(14px + env(safe-area-inset-left)); top:calc(62px + env(safe-area-inset-top)); min-height:44px; padding:0 16px; border-radius:22px; font-style:normal; font-size:15px }
  #cheatsBtn span, #book .key { display:none } }   /* no keys on a phone */
@media (prefers-reduced-motion: reduce) { #book, #book.open { transition:none; transform:none } #cheatsBtn, #book .key button { transition:none } #cheatsBtn:active, #book .key button:active { transform:none } }`;
  document.head.append(css);
  const el = document.createElement('section');
  el.id = 'book'; el.setAttribute('role', 'dialog'); el.setAttribute('aria-label', 'Black book'); el.setAttribute('aria-hidden', 'true');
  el.innerHTML = '<nav role="tablist"></nav><ul role="listbox"></ul><footer aria-live="polite"></footer>';
  document.body.append(el);
  const [nav, list, foot] = el.children, help = document.createElement('small');
  const active = new Set(); let page = 0, row = 0, open = false, busy = Promise.resolve();

  // The key that opens and closes the book, a KeyboardEvent.code. ` works too, until the player picks a key of their own.
  const STORE = 'rn-cheats-key', DEFAULT = 'F1';
  const usable = c => typeof c === 'string' && /^[A-Z][A-Za-z0-9]{1,30}$/.test(c) && !/^((Shift|Control|Alt|Meta|OS)(Left|Right)?|CapsLock|Fn|FnLock|Escape|Unidentified|Enter|Space|Backspace|Arrow(Up|Down|Left|Right)|Key[WASD]|F(4|5|6|8|9|10|11))$/.test(c);
  let key = DEFAULT, layout = null, capturing = false;
  try { const c = localStorage.getItem(STORE); if (usable(c)) key = c; } catch {}
  const opens = c => c === key || (key === DEFAULT && c === 'Backquote');
  const keyName = c => layout?.get(c)?.toUpperCase() || (c === 'Backquote' ? '`' : c.replace(/^(Key|Digit)(?=.$)/, '').replace(/([a-z])([A-Z0-9])/g, '$1 $2'));
  const button = (textContent, onclick, className = '') => {
    const b = Object.assign(document.createElement('button'), { type: 'button', tabIndex: -1, className, textContent, onclick });
    b.addEventListener('mousedown', e => e.preventDefault());        // the canvas keeps the focus
    return b;
  };
  const keyBtn = button('', () => capture(!capturing), 'now'), resetBtn = button('Reset', () => { resetKey(); say(`${keyName(key)} opens and closes this`); });
  const keyRow = Object.assign(document.createElement('div'), { className: 'key' });
  keyRow.append('Key:', keyBtn, resetBtn, button('Close', () => show(false)));
  el.append(keyRow);
  const openBtn = button('Cheats', () => show(true)), hint = document.createElement('span');
  openBtn.id = 'cheatsBtn'; openBtn.append(hint); document.body.append(openBtn);
  function paint() {
    const name = keyName(key);
    hint.textContent = ' · ' + name;
    help.textContent = `↑ ↓ choose · ← → page · Enter use · ${name} close`;
    keyBtn.textContent = capturing ? 'Press any key…' : name; keyBtn.setAttribute('aria-pressed', capturing);
    keyBtn.setAttribute('aria-label', capturing ? 'Press any key, Esc to cancel' : `Key: ${name}. Change it`);
    resetBtn.disabled = key === DEFAULT;
  }
  function capture(on) { if (on === capturing) return; capturing = on; paint(); say(on ? 'The new key opens and closes this. Esc to cancel' : pages[page].items[row]?.hint || ''); }
  function setKey(c) {
    if (!usable(c)) return false;
    key = c; try { localStorage.setItem(STORE, c); } catch {}
    paint(); return true;
  }
  function resetKey() { key = DEFAULT; try { localStorage.removeItem(STORE); } catch {} paint(); }
  navigator.keyboard?.getLayoutMap?.().then(m => { layout = m; paint(); }).catch(() => {});   // Chrome: the letter printed on this keyboard

  // The mouse is free while the book is open and goes back to the game if the game had it.
  const lockEl = () => document.pointerLockElement || document.webkitPointerLockElement || null;
  const typing = t => Boolean(t?.isContentEditable || t?.closest?.('input, textarea, [contenteditable]:not([contenteditable="false"])'));
  let resume = false;
  function freeMouse() {
    if (!lockEl()) return;
    resume = true;
    if (globalThis.rnPadCtl?.exitLock) globalThis.rnPadCtl.exitLock();   // input.js: this way it is not taken for an Esc to the game
    else (document.exitPointerLock || document.webkitExitPointerLock)?.call(document);
  }
  function returnMouse() {
    if (open || !resume || document.querySelector('dialog[open]') || typing(document.activeElement)) return;   // a question took over: it reopens the book
    resume = false;
    if (globalThis.rnPadCtl?.isExclusive?.()) globalThis.rnPadCtl.requestLock();
  }
  const onLock = () => openBtn.classList.toggle('locked', Boolean(lockEl()));
  for (const t of ['pointerlockchange', 'webkitpointerlockchange']) document.addEventListener(t, onLock);
  addEventListener('blur', () => capture(false));
  addEventListener('pointerdown', e => {
    if (capturing && !keyBtn.contains(e.target)) capture(false);
    // A click on the picture closes the book; the same click takes the mouse back in input.js.
    if (open && e.target?.tagName === 'CANVAS') { resume = false; show(false); }
  }, true);

  // One chunk at a time: rn_lua_buf is a single slot. Resolves to {err, out}; err 2 = the script VM is not up yet.
  const runLua = globalThis.rnLua = src => (busy = busy.catch(() => {}).then(async () => {
    const M = globalThis.rnModule;
    if (!M?._rn_lua_run) return { err: 2, out: '' };
    const put = new TextEncoder().encode(src), at = M._rn_lua_buf() >>> 0;
    if (put.length > 16000) return { err: 1, out: 'chunk too long' };
    M.HEAPU8.set(put, at); M.HEAPU8[at + put.length] = 0;
    const seq = M._rn_lua_run() >>> 0;
    for (let i = 0; (M._rn_lua_done() >>> 0) < seq; i++) { if (i > 300) return { err: 2, out: '' }; await new Promise(r => setTimeout(r, 10)); }
    const o = M._rn_lua_out() >>> 0; let n = o; while (M.HEAPU8[n]) n++;
    return { err: M._rn_lua_err() >>> 0, out: new TextDecoder().decode(M.HEAPU8.slice(o, n)) };
  }));
  // Every live entity sits in the flat table of the entity manager ([0x1abfe20]+0x20, 6000 slots, 0x59b190); its guid is at
  // +0x1c with the type in the low byte (14 person, 18 car). Scripts can only look one up with a guid object, so the chunk
  // makes spare ones from Vito's and each gets the guid of one entity. The item's chunk then sees E = {{d=metres, e=wrapper}},
  // nearest first (the world box at +0x238..0x24c lets an item skip buses), without Vito, his car or story characters (health above 300).
  async function aroundNow(it) {
    const n = 120, mk = await runLua(PLAYER + `rnG={} for i=1,${n} do rnG[i]=p:GetGuid() end local m=getmetatable(rnG[1]) local t=m.__tostring m.__tostring=nil local o={} for i=1,${n} do o[i]=string.match(tostring(rnG[i]),"%x+$") end m.__tostring=t return table.concat(o,",")`);
    if (mk.err || mk.out[0] === '!') return mk;
    const M = globalThis.rnModule, dv = new DataView(M.HEAPU8.buffer), u = a => a < dv.byteLength - 4 ? dv.getUint32(a, true) : 0, f = a => dv.getFloat32(a, true);
    const me = u(u(u(0x1abfe14) + 0x118) + 0x1c), slots = u(0x1abfe20) + 0x20, boxes = mk.out.split(',').map(a => u(parseInt(a, 16)));
    if (boxes.length !== n || boxes.some(b => u(b) !== me)) return { err: 1, out: 'guid objects not where expected' };
    let k = 0;
    for (let i = 0; i < 6000 && k < n; i++) { const e = u(slots + i * 4), g = e && u(e + 0x1c); if ((g & 255) !== it.near || (it.maxLen && Math.hypot(f(e + 0x244) - f(e + 0x238), f(e + 0x248) - f(e + 0x23c)) > it.maxLen)) continue; dv.setUint32(boxes[k++], g, true); }
    return runLua(PLAYER + `local E,o,mine={},p:GetPos(),p:GetOwner() for i=1,${k} do local e=game.entitywrapper:GetEntityByGUID(rnG[i]) if e then local ok,d=pcall(function() local q=e:GetPos() return math.sqrt((q.x-o.x)^2+(q.y-o.y)^2+(q.z-o.z)^2) end)
      if ok and d<${it.radius || 60} and not (mine and d<3) and (${it.near}~=14 or (e.health or 0)>0 and e.health<=300) then E[#E+1]={d=d,e=e} end end end rnG=nil table.sort(E,function(a,b) return a.d<b.d end) if #E==0 then return "!Nobody around" end ` + it.run);
  }
  // One at a time: the list goes through a global of the script VM in more than one step, and two at once (two cheats that scan the
  // street) took each other's.
  let turn = Promise.resolve();
  const around = it => { const r = turn.then(() => aroundNow(it)); turn = r.catch(() => {}); return r; };
  const say = t => { foot.firstChild ? foot.firstChild.textContent = t : foot.append(t); };
  async function use(it) {
    if (!it) return;                                  // no row is chosen
    if (it.near) { const r = await around(it); say(r.err ? (r.err === 2 ? 'Start playing first' : 'Not possible right now') : r.out.replace(/^!/, '')); if (r.err === 1) console.log('cheats: ' + it.id + ': ' + r.out); return; }
    if (it.js) { const t = await it.js(); draw(); say(t || it.hint); return; }
    if (it.jump) { show(false); globalThis.rnJumpChapter?.(it.jump) || globalThis.rnShell?.toast('Wait for the game to load'); return; }
    const turnOn = it.toggle && !active.has(it.id);
    const r = await runLua((it.raw ? '' : it.car ? CAR : PLAYER) + (it.toggle ? (turnOn ? it.on : it.off) : it.run));
    if (r.err || r.out[0] === '!') { say(r.err === 2 ? 'Start playing first' : r.err ? 'Not possible right now' : r.out.slice(1)); if (r.err === 1) console.log('cheats: ' + it.id + ': ' + r.out); return; }
    if (it.toggle) { turnOn ? active.add(it.id) : active.delete(it.id); it.mem?.(turnOn); draw(); globalThis.rnNativeCheats?.refresh?.(); }
    const msg = r.out || (turnOn ? `${it.label}: on` : `${it.label}: off`);
    say(msg);
    if (!open) globalThis.rnShell?.toast?.(msg);
  }
  globalThis.rnCheat = id => { const it = pages.flatMap(p => p.items).find(i => i.id === id); return it && use(it); };
  // Toggles survive deaths, loads and chapter changes: the entity is new each time, so they are asserted again.
  setInterval(() => {
    const on = pages.flatMap(p => p.items).filter(i => i.toggle && active.has(i.id));
    on.forEach(i => i.mem?.(true));   // the config load at 0xa4f5d9 rewrites the densities on a chapter or save load
    if (on.length) runLua('local p=game.game:GetActivePlayer() if p then ' + on.map(i => i.car ? `pcall(function() local c=p:GetOwner() if c and c.GetActualFuel then ${i.keep || i.on} end end)` : `pcall(function() ${i.keep || i.on} end)`).join(' ') + ' end');
  }, 1500);

  function draw() {
    nav.replaceChildren(...pages.map((p, i) => Object.assign(document.createElement('button'), { textContent: p.name, type: 'button', tabIndex: -1, onclick: () => { page = i; row = 0; draw(); } })));
    [...nav.children].forEach((b, i) => { b.setAttribute('role', 'tab'); b.setAttribute('aria-selected', i === page); });
    list.replaceChildren(...pages[page].items.map((it, i) => {
      const li = document.createElement('li'), s = document.createElement('span');
      li.dataset.id = it.id; li.append(it.label, s); s.textContent = it.toggle ? (active.has(it.id) ? 'on' : 'off') : it.state?.() || '';
      li.classList.toggle('on', active.has(it.id)); li.setAttribute('role', 'option'); li.setAttribute('aria-current', i === row);
      li.onmouseenter = () => { if (row !== i) { row = i; mark(); } }; li.onclick = () => { row = i; mark(); use(it); };
      return li;
    }));
    foot.replaceChildren('', help);
    mark();
  }
  function mark() {
    [...list.children].forEach((li, i) => { li.setAttribute('aria-current', i === row); if (i === row) li.scrollIntoView({ block: 'nearest' }); });
    say(pages[page].items[row]?.hint || '');
  }
  // For a page that changes on its own: the chosen entry and the message stay.
  function redraw() {
    if (!open || capturing) return;
    const id = list.children[row]?.dataset.id, text = foot.firstChild?.textContent, items = pages[page].items, at = items.findIndex(i => i.id === id);
    row = at >= 0 ? at : Math.min(row, items.length - 1); draw(); say(text);
  }
  function show(v, name) {
    if (v === open) return;
    if (name) { page = Math.max(0, pages.findIndex(p => p.name === name)); row = 0; }
    open = v; el.classList.toggle('open', v); el.setAttribute('aria-hidden', !v);
    if (v) { draw(); dispatchEvent(new Event('blur')); freeMouse(); }            // blur: input.js releases every held key, Vito stops
    else { capture(false); setTimeout(returnMouse, 0); }
  }
  const step = { ArrowUp: () => row = (row + pages[page].items.length - 1) % pages[page].items.length, ArrowDown: () => row = (row + 1) % pages[page].items.length };
  const act = code => {
    if (capturing) capture(false);                    // the pad moved on
    else if (step[code]) { step[code](); mark(); }
    else if (code === 'ArrowLeft' || code === 'ArrowRight') { page = (page + (code === 'ArrowLeft' ? pages.length - 1 : 1)) % pages.length; row = 0; draw(); }
    else if (code === 'Enter' || code === 'Space') use(pages[page].items[row]);
    else if (code === 'Escape' || code === 'Backspace') show(false);
  };
  addEventListener('keydown', e => {
    if (e.metaKey || e.ctrlKey || e.altKey || typing(e.target) || globalThis.rnFeedback?.isOpen?.()) return;
    if (capturing) {
      e.preventDefault(); e.stopImmediatePropagation();
      if (e.repeat) return;
      if (e.code === 'Escape') capture(false);
      else if (setKey(e.code)) { capture(false); say(`${keyName(key)} opens and closes this`); }
      return;
    }
    if (opens(e.code)) { e.preventDefault(); e.stopImmediatePropagation(); if (!e.repeat) show(!open); return; }
    if (!open) return;
    if (['KeyW', 'KeyA', 'KeyS', 'KeyD'].includes(e.code)) return;   // keep walking with the book open
    e.preventDefault(); e.stopImmediatePropagation(); act(e.code);
  }, true);
  // Pad: L3 + R3 opens; while open its D-pad, A and B drive the book and input.js sends the game a neutral pad.
  let prev = 0;
  const bits = () => { let m = 0; for (const g of navigator.getGamepads?.() || []) if (g) [10, 11, 12, 13, 14, 15, 0, 1].forEach((b, i) => { if (g.buttons[b]?.pressed) m |= 1 << i; }); return m; };
  (function pad() {
    const m = bits(), hit = m & ~prev; prev = m;
    if (!globalThis.rnFeedback?.isOpen?.()) {
      if ((m & 3) === 3 && (hit & 3)) show(!open);
      else if (open) ['ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight', 'Enter', 'Escape'].forEach((k, i) => { if (hit & (4 << i)) act(k); });
    }
    requestAnimationFrame(pad);
  })();
  paint(); onLock();
  const byId = id => pages.flatMap(p => p.items).find(i => i.id === id);
  globalThis.rnNativeRows = ['god', 'ammo', 'cops', 'eyes', 'heal', 'cash', 'all', 'tank', 'valet', 'fix'].map(byId).filter(Boolean).map(it => ({
    text: () => it.label + (it.toggle ? (active.has(it.id) ? ': on' : ': off') : ''), run: () => use(it) }));
  globalThis.rnNativeRows.push({ text: () => 'All cheats', run: () => show(true) });
  globalThis.rnBook = { show, redraw, isOpen: () => open };
  globalThis.rnCheats = { open: name => show(true, name), close: () => show(false), toggle: () => show(!open), getKey: () => key, setKey, resetKey };
})();
