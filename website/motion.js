(() => {
  const root = document.documentElement;
  const toggle = document.querySelector('.motion-toggle');
  const reduced = matchMedia('(prefers-reduced-motion: reduce)');
  let paused = false;
  try { paused = localStorage.getItem('dzjs-motion') === 'paused'; } catch (_) {}
  function sync() {
    const still = paused || reduced.matches;
    root.classList.toggle('motion-paused',still);
    toggle.setAttribute('aria-pressed',String(still));
    toggle.querySelector('span').textContent = reduced.matches ? '已减少动效' : paused ? '开启动效' : '暂停动效';
    toggle.disabled = reduced.matches;
    root.dispatchEvent(new Event('motionchange'));
  }
  toggle.addEventListener('click', () => {
    paused = !paused;
    try { localStorage.setItem('dzjs-motion',paused ? 'paused' : 'on'); } catch (_) {}
    sync();
  });
  reduced.addEventListener('change',sync);
  sync();

  // Cache layout coordinates, not animated rectangles. Scrolling never moves its own trigger.
  const tracks = [
    ['rise', '.stat, .feature-card'],
    ['demo', '.experience-grid article'],
    ['scan', '.support-row'],
    ['check', '.req-item'],
    ['join', '.version-card'],
    ['timeline', '.log-item'],
    ['fan', '#sponsors .sponsor-card'],
    ['tile', '.credit-card'],
    ['message', '.qq-card > div, .qq-grid article']
  ];
  // Keep each text block intact. A soft vertical mask can reveal wrapped lines
  // without splitting the text or changing line breaks, selection or links.
  const copySelector = `
    .brand > span, .nav a, .trust-inner span, .footer-inner > *,
    .section-intro > *, .support-copy > *, .download-head > *, .req-copy > :not(.req-grid),
    .stat > *, .feature-card :is(.card-index,h3,p,a), .experience-grid article > :is(span,h3,p),
    .support-row > *, .req-item > *, .version-card > *, .download-note, .download-qq > *,
    .log-item :is(time,.log-ver,h3,li), .sponsor-card :is(.sponsor-tier,h3,p,li), .sponsor-action > *,
    .qq-main :is(h1,h3,p,li), .qq-actions a`;
  const home = document.querySelector('.story');
  const dialog = document.querySelector('.modal-dialog');
  let items = [], text = [], terms = [], frame = 0, viewport, maxScroll;
  function offset(el, stop) {
    let top = 0;
    for (let n = el; n && n !== stop; n = n.offsetParent) top += n.offsetTop;
    return top;
  }
  function measureCopy(nodes, container) {
    return [...nodes].map(el => {
      const top = offset(el,container);
      const height = el.offsetHeight;
      const multiline = el.matches('h1,h2,h3,p,li') && !container &&
        height > 1.5 * parseFloat(getComputedStyle(el).lineHeight);
      return {el,top,bottom:top + height,multiline};
    });
  }
  function revealCopy(list, y, height, limit) {
    const lower = Math.min(220,height * .3);
    const upper = Math.min(140,height * .18);
    for (const item of list) {
      const {el,top,bottom,multiline} = item;
      // Shorten the ramp at document boundaries so the first and last lines
      // reach full contrast even when the viewport can't scroll any further.
      const fromBottom = (y + height - top) / Math.max(1,Math.min(lower,limit + height - top));
      const fromTop = (bottom - y) / Math.max(1,Math.min(upper,bottom));
      const p = Math.max(0,Math.min(1,fromBottom,fromTop));
      const direction = fromBottom < fromTop ? 1 : -1;
      if (item.last === p && (p === 0 || p === 1 || item.direction === direction)) continue;
      item.last = p;
      item.direction = direction;
      const level = p * p * (3 - 2 * p);
      el.style.setProperty('--ink-level',level.toFixed(4));
      if (multiline && p > 0 && p < 1) {
        el.dataset.edge = direction > 0 ? 'bottom' : 'top';
      } else if (el.hasAttribute('data-edge')) {
        el.removeAttribute('data-edge');
      }
    }
  }
  function layout() {
    const nodes = [];
    for (const [name,selector] of tracks) {
      document.querySelectorAll(selector).forEach(el => {
        el.dataset.motion = name;
        nodes.push(el);
      });
    }
    const copy = document.querySelectorAll(copySelector);
    const lines = dialog ? dialog.querySelectorAll('p,h3,li') : [];
    for (const el of [...copy,...lines]) el.dataset.copy = '';
    viewport = innerHeight;
    maxScroll = root.scrollHeight - viewport;
    text = home ? [] : measureCopy(copy);
    terms = measureCopy(lines,dialog);
    items = home ? [] : nodes.map(el => {
      const top = offset(el);
      const index = Array.prototype.indexOf.call(el.parentElement.children, el);
      const stagger = Math.min(index, 3) * .035;
      return {el,top,bottom:top + el.offsetHeight,stagger};
    });
    paint();
  }
  function paint() {
    frame = 0;
    if (root.classList.contains('motion-paused')) return;
    const y = scrollY;
    if (dialog && dialog.clientHeight) {
      revealCopy(terms,dialog.scrollTop,dialog.clientHeight,dialog.scrollHeight - dialog.clientHeight);
    }
    revealCopy(text,y,viewport,maxScroll);
    for (const item of items) {
      const {el,top,bottom,stagger} = item;
      // Complete the last row even when the page runs out of scroll distance.
      const end = Math.min(top - viewport * (.61 - stagger),maxScroll);
      const enter = 1 - (end - y) / (viewport * .39);
      const exit = (bottom - y) / (viewport * .16);
      const p = Math.max(0,Math.min(1,enter,exit));
      if (item.last === p) continue;
      item.last = p;
      el.style.setProperty('--reveal', (p * p * (3 - 2 * p)).toFixed(4));
    }
  }
  function queue() { if (!frame) frame = requestAnimationFrame(paint); }
  root.addEventListener('motionchange',queue);
  addEventListener('scroll',queue,{passive:true});
  addEventListener('resize',layout);
  addEventListener('pageshow',layout);
  if ('ResizeObserver' in window) {
    const resize = new ResizeObserver(layout);
    resize.observe(document.body);
    if (dialog) resize.observe(dialog);
  }
  if (dialog) dialog.addEventListener('scroll',queue,{passive:true});
  document.fonts?.ready.then(layout);
  const log = document.querySelector('.changelog-list');
  if (log) new MutationObserver(layout).observe(log,{childList:true});
  layout();
})();

(() => {
  const story = document.querySelector('.story');
  if (!story) return;
  const root = document.documentElement;
  const scene = story.querySelector('.story-scene');
  const card = story.querySelector('.story-card');
  const faces = [...story.querySelectorAll('.story-face')];
  const copies = [...story.querySelectorAll('.story-copy')];
  const labels = [...story.querySelectorAll('.app-icon span')];
  const body = story.querySelector('.story-body');
  const prev = story.querySelector('.deck-prev');
  const forward = story.querySelector('.deck-forward');
  const count = story.querySelector('.deck-count');
  const next = story.querySelector('.story-next');
  const narrow = matchMedia('(max-width: 900px)');
  const wave = story.querySelector('.story-wave');
  const ctx = wave.getContext('2d');
  let still = root.classList.contains('motion-paused');
  let frame, active, current = -1, progress = 0;
  const clamp = x => Math.max(0, Math.min(1, x));
  function smooth(x, from, to) {
    const t = clamp((x - from) / (to - from));
    return t * t * (3 - 2 * t);
  }

  // Draw once per resize. The lines stay anchored while the window turns.
  function drawWave() {
    if (!ctx) return;
    const w = scene.clientWidth, h = scene.clientHeight;
    const ratio = Math.min(2, devicePixelRatio);
    wave.width = Math.round(w * ratio);
    wave.height = Math.round(h * ratio);
    ctx.scale(wave.width / 1440, wave.height / 900);
    const dark = root.classList.contains('dark');
    const glow = ctx.createRadialGradient(1180,500,0,1180,500,680);
    glow.addColorStop(0, dark ? '#145347' : '#b5efde');
    glow.addColorStop(1, dark ? '#14534700' : '#b5efde00');
    ctx.fillStyle = glow;
    ctx.fillRect(0,0,1440,900);
    const gradient = ctx.createLinearGradient(0,0,1440,0);
    gradient.addColorStop(0, 'transparent');
    gradient.addColorStop(.38, dark ? '#83fddd20' : '#38b89a25');
    gradient.addColorStop(.8, dark ? '#79e2c654' : '#059f7970');
    gradient.addColorStop(1, dark ? '#6cf8ce42' : '#099e783d');
    ctx.strokeStyle = gradient;
    ctx.lineWidth = narrow.matches ? 1.35 : .85;
    for (let i = 0; i <= 52; i++) {
      const t = i / 52;
      ctx.beginPath();
      ctx.moveTo(-20, 820 - t * 130);
      ctx.bezierCurveTo(460, 805 + t * 70, 515, 510 + t * 290, 890, 545 + t * 180);
      ctx.bezierCurveTo(1230, 575 + t * 100, 1200, 125 + t * 515, 1490, 105 + t * 300);
      ctx.stroke();
    }
  }

  // A single 3D transform keeps both HTML faces aligned and the screenshot sharp.
  const matrix = window.StoryMath && new StoryMath.Matrix4();
  const scale = matrix && new StoryMath.Vector3();
  function turn(t) {
    if (still) { card.style.transform = 'none'; return; }
    const angle = t <= 1 ? -7 - 173 * t : -180 * t;
    const size = 1 - (narrow.matches ? .095 : .13) * Math.max(0,1 - t);
    if (matrix) {
      matrix.makeRotationY(angle * Math.PI / 180).scale(scale.setScalar(size));
      card.style.transform = `matrix3d(${matrix.elements.join(',')})`;
    } else {
      card.style.transform = `rotateY(${angle}deg) scale(${size})`;
    }
    card.style.setProperty('--edge',1 - smooth(Math.abs(angle % 180 + 90),1,8));
    showSide(angle > -90 ? 0 : angle > -270 ? 1 : 2);
  }
  function showSide(index) {
    if (active === index) return;
    active = index;
    card.classList.toggle('comparing',index === 2);
    copies.forEach((copy, i) => {
      copies[i].inert = faces[i].inert = i !== index;
    });
  }
  function renderCover(p) {
    progress = p;
    const flip = smooth(p,1,2);
    const t = smooth(p,.04,.84) + flip;
    body.style.setProperty('--flip',flip);
    if (still) showSide(Math.round(p));
    turn(t);

    labels.forEach((label,i) => {
      label.style.opacity = still ? 1 : smooth(p,.45 + i * .035,.70 + i * .035);
    });
    copies.forEach((copy, side) => {
      [...copy.children].forEach((child,i) => {
        const delay = i * .024;
        const opacity = still ? Number(side === active) : side === 2
          ? smooth(p,1.47 + delay,1.9 + delay)
          : side === 1 ? smooth(p,.365 + delay,.775 + delay) * (1 - smooth(p,1.04 + delay,1.38 + delay))
          : 1 - smooth(p,.09 + delay,.445 + delay);
        child.style.opacity = opacity;
        child.style.setProperty('--ink-level',opacity);
        child.style.transform = `translateY(${(side ? 34 : -34) * (1 - opacity)}px)`;
      });
    });
  }
  // Reparent the original nodes rather than cloning them: links, version data
  // and the download dialog retain their existing handlers. No JS = normal page.
  const slides = [
    ['top','界面预览'], ['compatibility','通用性'],
    ['comparison','图标对比'], ['evidence','行为记录','.section-intro'],
    ['features','能力','.section-intro'], ['experience','体验','.section-intro'],
    ['support','支持','.support-copy'], ['requirements','运行环境','.req-copy'],
    ['download','下载','.download-head'], ['changelog','更新日志','.section-intro'],
    ['sponsors','赞助','.section-intro'], ['credits','致谢','.section-intro'],
    ['community','交流群','.qq-card']
  ].map(([id,title,selector]) => {
    if (!selector) return {id,title};
    const panel = document.getElementById(id);
    const left = panel.querySelector(selector);
    const content = left.parentElement;
    const right = document.createElement('div');
    right.className = 'chapter-right';
    left.classList.add('chapter-left');
    if (id === 'requirements') right.append(left.querySelector('.req-grid'));
    if (id === 'features') left.append(panel.querySelector('.stat-row'),document.querySelector('.trust-strip'));
    if (id === 'credits') left.append(document.querySelector('.site-footer'));
    if (id === 'sponsors') left.append(panel.querySelector('.sponsor-action'));
    if (id === 'download') left.append(panel.querySelector('.download-qq'));
    right.append(...[...content.children].filter(el => el !== left));
    const grid = document.createElement('div');
    grid.className = 'chapter-grid';
    grid.append(left,right);
    grid.querySelectorAll('[data-motion]:not(.log-item)').forEach(el => {
      const siblings = el.parentElement.children;
      el.style.setProperty('--order', Math.min(5, Array.prototype.indexOf.call(siblings,el)));
    });
    panel.replaceChildren(grid);
    panel.classList.add('chapter');
    panel.setAttribute('aria-label',title);
    panel.hidden = true;
    scene.insertBefore(panel,scene.querySelector('.story-controls'));
    return {id,title,panel};
  });

  function createTimeline(log) {
    const panel = log.closest('.chapter');
    const pager = document.createElement('div');
    pager.className = 'log-pager';
    pager.innerHTML = `<button type="button" class="log-back" aria-label="更早的版本" title="更早的版本">${prev.innerHTML}</button>
      <select aria-label="选择日志版本"></select>
      <button type="button" class="log-forward" aria-label="更新的版本" title="更新的版本">${forward.innerHTML}</button>
      <button type="button" class="log-play"></button>
      <button type="button" class="log-latest" title="跳到最新版">最新</button>`;
    log.before(pager);
    log.tabIndex = 0;
    log.setAttribute('role','region');
    log.setAttribute('aria-label','版本记录');
    const versions = pager.querySelector('select');
    const [older,newer,play,latest] = pager.querySelectorAll('button');
    const icons = document.querySelector('.motion-toggle');
    const duration = 2450;
    let releases = [], index = 0, line = 0, total = 0, playbackFrame, playing = true;
    const finished = () => index === releases.length - 1 && line === releases[index].lines.length;

    function controls() {
      versions.value = String(index);
      older.disabled = index === 0;
      newer.disabled = index === releases.length - 1;
      play.title = playing ? '暂停输出' : finished() ? '从头播放' : '继续输出';
      play.setAttribute('aria-label',play.title);
      play.replaceChildren(icons.querySelector(playing ? '.pause' : '.play').cloneNode(true));
      pager.style.setProperty('--played',(index + 1) / releases.length);
    }
    function schedule() {
      cancelAnimationFrame(playbackFrame);
      if (!playing || panel.hidden || document.hidden) return;
      // Count each version heading and line once. Catch up after slow frames
      // without extending playback as the release history grows.
      const offset = releases[index].start + line;
      const start = performance.now();
      let shown = offset;
      function tick(now) {
        const target = Math.min(total, offset + Math.floor((now - start) * total / duration));
        while (shown < target) {
          advance();
          shown++;
        }
        const bottom = log.scrollHeight - log.clientHeight;
        if (shown === total) {
          playing = false;
          controls();
          log.scrollTop = bottom;
          return;
        }
        log.scrollTop += (bottom - log.scrollTop) * .4;
        playbackFrame = requestAnimationFrame(tick);
      }
      playbackFrame = requestAnimationFrame(tick);
    }
    function pause() {
      if (!playing) return;
      playing = false;
      controls();
      cancelAnimationFrame(playbackFrame);
    }
    function advance() {
      const entry = releases[index];
      if (line < entry.lines.length) {
        entry.lines[line++].hidden = false;
      } else {
        entry.node.removeAttribute('aria-current');
        index++;
        line = 0;
        releases[index].node.hidden = false;
        releases[index].node.setAttribute('aria-current','step');
        controls();
      }
    }
    function select(i, autoplay = false) {
      index = i;
      const entry = releases[index];
      line = autoplay ? 0 : entry.lines.length;
      releases.forEach(({node,lines},j) => {
        node.hidden = j > index;
        if (j === index) node.setAttribute('aria-current','step');
        else node.removeAttribute('aria-current');
        lines.forEach(li => { li.hidden = j > index || (j === index && autoplay); });
      });
      playing = autoplay && !finished();
      log.classList.toggle('reading',!playing);
      controls();
      log.scrollTo({top:entry.node.offsetTop,behavior:'instant'});
      schedule();
    }
    function refresh() {
      if (!log.children.length) return;
      // version.txt is newest first. Keep the visual and keyboard reading order chronological.
      observer.disconnect();
      total = -1; // The first heading is visible immediately.
      releases = [...log.children].reverse().map(node => {
        const lines = [...node.querySelectorAll('li')];
        const start = total + 1;
        total = start + lines.length;
        return {node, lines, start, name:node.querySelector('.log-ver').textContent};
      });
      log.replaceChildren(...releases.map(entry => entry.node));
      observer.observe(log,{childList:true});
      versions.replaceChildren(...releases.map(({name},i) =>
        new Option(`${name}  ·  ${i+1}/${releases.length}`,i)).reverse());
      select(still ? releases.length - 1 : 0,!still);
    }
    const observer = new MutationObserver(refresh);
    refresh();
    older.onclick = () => select(index - 1);
    newer.onclick = () => select(index + 1);
    latest.onclick = () => select(releases.length - 1);
    versions.onpointerdown = pause;
    versions.onkeydown = pause;
    versions.onchange = () => select(Number(versions.value));
    play.onclick = () => {
      if (playing) return pause();
      if (finished()) return select(0,true);
      playing = true;
      log.classList.remove('reading');
      controls();
      schedule();
    };
    for (const event of ['wheel','pointerdown','keydown']) log.addEventListener(event,pause,{passive:true});
    document.addEventListener('visibilitychange',schedule);
    root.addEventListener('motionchange',() => {
      if (!root.classList.contains('motion-paused')) return;
      if (panel.hidden && playing) select(releases.length - 1);
      else pause();
    });
    return () => {
      if (!panel.hidden) log.scrollTop = playing ? log.scrollHeight : releases[index].node.offsetTop;
      schedule();
    };
  }
  const syncTimeline = createTimeline(document.querySelector('.changelog-list'));

  function coverTo(target, animate) {
    cancelAnimationFrame(frame);
    if (still || !animate || progress === target) return renderCover(target);
    const initial = progress, start = performance.now();
    function tick(now) {
      const t = clamp((now - start) / (Math.max(initial,target) > 1 ? 860 : 660));
      renderCover(initial + (target - initial) * t);
      if (t < 1) frame = requestAnimationFrame(tick);
      else if (target === 2 && autoCompare) sweep();
    }
    frame = requestAnimationFrame(tick);
  }
  const indexOf = hash => slides.findIndex(s => '#' + s.id === hash);
  const range = story.querySelector('.compare-range');
  let autoCompare = false, sweepFrame, hold;
  function split(value) {
    range.value = value;
    range.parentElement.style.setProperty('--split',range.value + '%');
    range.setAttribute('aria-valuetext',`对比图分界 ${range.value}%`);
  }
  function stopCompare() {
    autoCompare = false;
    cancelAnimationFrame(sweepFrame);
    clearTimeout(hold);
  }
  function sweep() {
    autoCompare = true;
    split(0);
    const start = performance.now();
    function step(now) {
      const p = clamp((now - start) / 1800);
      split(p < 1 ? Math.min(99,Math.round(100 * smooth(p,0,1))) : 100);
      if (p < 1) sweepFrame = requestAnimationFrame(step);
      else hold = setTimeout(() => show(indexOf('#evidence')),2000);
    }
    sweepFrame = requestAnimationFrame(step);
  }
  range.addEventListener('pointerdown',stopCompare);
  range.addEventListener('input',() => { stopCompare(); split(range.value); });
  range.addEventListener('focus',stopCompare);
  document.addEventListener('visibilitychange',() => { if (document.hidden) stopCompare(); });
  const modal = document.getElementById('legal-modal');
  const navLinks = document.querySelectorAll('.nav a[href^="#"]');
  const pad = n => String(n).padStart(2,'0');
  function show(index, historyMode = 'replaceState') {
    if (index < 0 || index >= slides.length || current === index || !modal.hidden) return;
    const before = current;
    stopCompare();
    current = index;
    const {id,title,panel} = slides[index];
    const old = slides[before]?.panel || body;
    const moveFocus = old.contains(document.activeElement);
    scene.style.setProperty('--direction',index < before ? -1 : 1);
    document.body.dataset.screen = id;
    body.hidden = Boolean(panel);
    for (const slide of slides) if (slide.panel) slide.panel.hidden = slide.panel !== panel;
    syncTimeline();
    if (panel) {
      cancelAnimationFrame(frame);
      panel.querySelectorAll('.chapter-grid,.chapter-left,.chapter-right').forEach(el => { el.scrollTop = 0; });
    } else {
      body.scrollTop = 0;
      if (id === 'comparison') {
        autoCompare = !still && before === 1 && !!historyMode;
        split(autoCompare ? 0 : 50);
      }
      coverTo(index,before >= 0 && !slides[before].panel && Math.abs(index - before) === 1);
    }
    prev.disabled = index === 0;
    forward.disabled = index === slides.length - 1;
    count.textContent = `${pad(index + 1)} / ${slides.length}　${title}`;
    next.querySelector('span').textContent = slides[index+1] ? `下一节 · ${slides[index+1].title}` : '回到首页';
    story.style.setProperty('--progress',(index+1)/slides.length);
    navLinks.forEach(a => {
      if (a.hash !== '#' + id) { a.removeAttribute('aria-current'); return; }
      a.setAttribute('aria-current','page');
      const nav = a.parentElement;
      if (nav.scrollWidth > nav.clientWidth) {
        nav.scrollLeft = a.offsetLeft - nav.offsetLeft - (nav.clientWidth - a.offsetWidth) / 2;
      }
    });
    if (historyMode) history[historyMode](null,'','#' + id);
    if (moveFocus) {
      const target = panel || body;
      target.tabIndex = -1;
      target.focus({preventScroll:true});
    }
  }
  prev.onclick = () => show(current - 1,'pushState');
  forward.onclick = () => show(current + 1,'pushState');
  next.onclick = () => show((current + 1) % slides.length,'pushState');
  document.addEventListener('click',event => {
    if (event.defaultPrevented || event.ctrlKey || event.metaKey || event.shiftKey || event.altKey) return;
    const link = event.target.closest('a[href^="#"]');
    const index = link ? indexOf(link.hash) : -1;
    if (index < 0) return;
    event.preventDefault();
    show(index,'pushState');
  });
  function followHash() { show(Math.max(0,indexOf(location.hash)),null); }
  addEventListener('hashchange',followHash);
  addEventListener('popstate',followHash);

  // Only overflowing content (short windows or a long release note) scrolls
  // locally. At its boundary a new gesture advances the fixed stage.
  function canReadMore(node, delta) {
    for (let el = node; el && el !== document.body; el = el.parentElement) {
      if (!el.matches('.chapter-grid,.chapter-left,.chapter-right,.story-body,.changelog-list')) continue;
      if (el.scrollHeight <= el.clientHeight + 1 || getComputedStyle(el).overflowY !== 'auto') continue;
      if (delta < 0 ? el.scrollTop > 1 : el.scrollTop + el.clientHeight < el.scrollHeight - 1) return true;
    }
    return false;
  }
  let lastWheel = -Infinity, lastChange = -Infinity, sum = 0;
  function navigate(step) {
    if (step > 0 && slides[current].id === 'comparison' && !still) {
      if (!autoCompare) sweep();
      return;
    }
    show(current + step);
  }
  addEventListener('wheel', event => {
    if (event.ctrlKey || !modal.hidden || Math.abs(event.deltaX) > Math.abs(event.deltaY)) return;
    const delta = event.deltaY * (event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? innerHeight : 1);
    const now = performance.now(), gap = now - lastWheel;
    lastWheel = now;
    if (canReadMore(event.target,delta)) { sum = 0; return; }
    event.preventDefault();
    if (now - lastChange < 520 || (gap < 115 && now - lastChange < 950)) return;
    if (gap > 180 || Math.sign(sum) !== Math.sign(delta)) sum = 0;
    sum += delta;
    if (Math.abs(sum) < 32) return;
    navigate(Math.sign(sum));
    sum = 0;
    lastChange = now;
  },{passive:false});
  let touch;
  addEventListener('touchstart',e => {
    const p = e.touches[0];
    touch = e.touches.length === 1 && modal.hidden && !e.target.closest('select,.nav,.compare-range') ?
      {x:p.clientX,y:p.clientY,up:canReadMore(e.target,1),down:canReadMore(e.target,-1)} : null;
  },{passive:true});
  addEventListener('touchend', e => {
    if (!touch || !modal.hidden) return;
    const p = e.changedTouches[0], dy = touch.y - p.clientY, dx = touch.x - p.clientX;
    // A sideways swipe can always leave a long section without scrolling it first.
    if (Math.abs(dx) > 60 && Math.abs(dx) > Math.abs(dy)) {
      show(current + Math.sign(dx));
    } else if (Math.abs(dy) > 48 && Math.abs(dy) > Math.abs(dx) && !(dy > 0 ? touch.up : touch.down)) {
      navigate(Math.sign(dy));
    }
    touch = null;
  },{passive:true});
  addEventListener('keydown',event => {
    if (!modal.hidden || event.ctrlKey || event.altKey || event.metaKey || event.target.closest('select,input,textarea,[contenteditable]')) return;
    const step = {ArrowDown:1,ArrowRight:1,PageDown:1,ArrowUp:-1,ArrowLeft:-1,PageUp:-1,Home:-current,End:slides.length-1-current}[event.key];
    if (typeof step !== 'number' || (['ArrowUp','ArrowDown'].includes(event.key) && canReadMore(event.target,step))) return;
    event.preventDefault();
    if (!event.repeat) {
      if (['ArrowDown','PageDown'].includes(event.key)) navigate(step);
      else show(current + step);
    }
  });
  root.addEventListener('motionchange', () => {
    still = root.classList.contains('motion-paused');
    stopCompare();
    if (current <= 2) coverTo(current,false);
  });
  story.classList.add('enhanced');
  root.classList.add('deck');
  followHash();
  drawWave();
  if ('ResizeObserver' in window) new ResizeObserver(drawWave).observe(scene);
  else addEventListener('resize',drawWave);
  document.querySelector('.theme-toggle').addEventListener('click',drawWave);
})();
