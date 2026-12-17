/*
 * Host test of the login screen's theme choice (res/lightdm/theme/likeos/
 * js/greeter.js): the page runs in gjs over a small stand-in for the
 * document, the greeter's objects and the clock, with the greeter's
 * settings read from the file given as the first argument the way the
 * greeter reads them (a key file; a missing key is an exception).
 *
 *   gjs -m test-greeter-theme.js GREETER.JS CONF EXPECT [MODE]
 *
 * EXPECT is "classic", or "cde:<palette file>:<tile|stretch>" with the
 * palette whose colours the page must take.  MODE: "late" (the settings
 * object appears only after the page started), "noload" (the stylesheet
 * never loads), "error" (it fails to load).  Prints PASS/FAIL lines; exits
 * 1 on any failure.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
import GLib from 'gi://GLib';
import System from 'system';

const [jsPath, confPath, expect, mode] = ARGV;
const dec = new TextDecoder();
const read = p => dec.decode(GLib.file_get_contents(p)[1]);

let failed = 0;
function check(ok, what) {
	print((ok ? 'PASS ' : 'FAIL ') + what);
	if (!ok)
		failed++;
}

/* --- the greeter's settings: a key file -------------------------------- */
function keyFile(text) {
	const kf = {};
	let sec = null;
	for (let line of text.split('\n')) {
		line = line.trim();
		if (!line || line[0] === '#')
			continue;
		if (line[0] === '[') {
			sec = line.slice(1, line.indexOf(']'));
			kf[sec] = kf[sec] || {};
			continue;
		}
		const eq = line.indexOf('=');
		if (sec && eq > 0)
			kf[sec][line.slice(0, eq).trim()] = line.slice(eq + 1).trim();
	}
	return kf;
}
const conf = keyFile(read(confPath));
const greeterConfig = {
	get_str(section, key) {
		if (!conf[section] || !(key in conf[section]))
			throw new Error('Key file does not have key "' + key + '"');
		return conf[section][key];
	},
};

/* --- the clock: timers run when the test says so ------------------------ */
let now = 0;
let timers = [];
let nextId = 1;
function setTimeout_(fn, ms) {
	const id = nextId++;
	timers.push({id, at: now + (ms || 0), fn});
	return id;
}
function clearTimeout_(id) {
	timers = timers.filter(t => t.id !== id);
}
function advance(ms) {
	const end = now + ms;
	for (;;) {
		timers.sort((a, b) => a.at - b.at);
		const t = timers[0];
		if (!t || t.at > end)
			break;
		timers.shift();
		now = t.at;
		t.fn();
	}
	now = end;
}

/* --- a small document --------------------------------------------------- */
class ClassList {
	constructor() { this.s = new Set(); }
	add(...c) { c.forEach(x => this.s.add(x)); }
	remove(...c) { c.forEach(x => this.s.delete(x)); }
	toggle(c, on) {
		if (on === undefined)
			on = !this.s.has(c);
		if (on) this.s.add(c); else this.s.delete(c);
		return on;
	}
	contains(c) { return this.s.has(c); }
	get size() { return this.s.size; }
}
class Style {
	constructor() { this.props = {}; this.visibility = ''; this.background = ''; }
	setProperty(k, v) { this.props[k] = v; }
	removeProperty(k) { delete this.props[k]; }
}
class Element {
	constructor(tag, id) {
		this.tagName = tag.toUpperCase();
		this.id = id || '';
		this.className = '';
		this.classList = new ClassList();
		this.style = new Style();
		this.children = [];
		this.parentNode = null;
		this.attrs = {};
		this.hidden = false;
		this.textContent = '';
		this.value = '';
		this.disabled = false;
		this.offsetWidth = 0;
	}
	get firstChild() { return this.children[0] || null; }
	get firstElementChild() { return this.children[0] || null; }
	appendChild(c) {
		if (c.parentNode)
			c.parentNode.removeChild(c);
		c.parentNode = this;
		this.children.push(c);
		if (this.onchild)
			this.onchild(c);
		return c;
	}
	insertBefore(c, ref) {
		if (c.parentNode)
			c.parentNode.removeChild(c);
		const i = this.children.indexOf(ref);
		if (i < 0)
			throw new Error('insertBefore: not a child');
		c.parentNode = this;
		this.children.splice(i, 0, c);
		return c;
	}
	removeChild(c) {
		this.children = this.children.filter(x => x !== c);
		c.parentNode = null;
		return c;
	}
	setAttribute(k, v) { this.attrs[k] = String(v); }
	getAttribute(k) { return k in this.attrs ? this.attrs[k] : null; }
	removeAttribute(k) { delete this.attrs[k]; }
	addEventListener() {}
	focus() { doc.activeElement = this; }
	blur() {}
	contains(x) {
		for (; x; x = x.parentNode)
			if (x === this)
				return true;
		return false;
	}
}

const byId = {};
function make(tag, id, parent, cls) {
	const e = new Element(tag, id);
	if (cls) {
		e.className = cls;
		cls.split(' ').forEach(c => e.classList.add(c));
	}
	if (id)
		byId[id] = e;
	if (parent)
		parent.appendChild(e);
	return e;
}

const html = new Element('html');
const head = make('head', null, html);
const body = make('body', null, html);
/* The parts of index.html the page reaches. */
make('span', 'time-hm', body);
make('span', 'time-period', body);
make('div', 'date', body);
const card = make('form', 'card', body, 'card');
make('img', 'avatar-img', make('div', 'avatar', card, 'avatar'));
make('span', 'avatar-letter', byId.avatar);
make('h1', 'name', card, 'name');
make('p', 'subtitle', card, 'subtitle');
const fields = make('div', null, card, 'fields');
make('input', 'username', fields, 'input');
make('input', 'password', fields, 'input');
const notes = make('div', null, card, 'notes');
make('span', 'status-text', make('p', 'status', notes, 'note status'));
make('p', 'caps', notes, 'note caps');
const label = make('span', null, make('button', 'submit', card, 'primary'), 'label');
make('use', null, make('svg', 'switch-glyph', make('button', 'switch', body, 'link')));
make('span', 'switch-label', byId.switch);
make('span', 'layout-name', make('span', 'layout', body));
make('button', 'power', body);
const menu = make('div', 'power-menu', body);
make('button', 'act-restart', menu);
make('button', 'act-shutdown', menu);
const cardBefore = card.children.slice();

const links = [];
head.onchild = c => {
	if (c.tagName === 'LINK')
		links.push(c);
};

const doc = {
	body,
	head,
	documentElement: html,
	activeElement: null,
	getElementById: id => byId[id] || null,
	querySelector: q => ({'.notes': notes, '#submit .label': label})[q] || null,
	createElement: tag => new Element(tag),
	addEventListener() {},
};

const lightdm = {
	hostname: 'testbox',
	users: [],
	select_user_hint: null,
	lock_hint: false,
	can_restart: true,
	can_shutdown: true,
	layout: null,
	in_authentication: false,
};
const win = {
	__LightDMGreeter: lightdm,
	localStorage: {getItem: () => null, setItem() {}},
};
if (mode !== 'late')
	win.__GreeterConfig = greeterConfig;

/* --- run the page ------------------------------------------------------- */
const src = read(jsPath);
// eslint-disable-next-line no-new-func
new Function('window', 'document', 'setTimeout', 'clearTimeout', src)(
	win, doc, setTimeout_, clearTimeout_);

if (mode === 'late') {
	advance(200);
	check(links.length === 0, 'late: nothing before the settings appear');
	win.__GreeterConfig = greeterConfig;
}
advance(100);

const classic = () => {
	check(html.classList.size === 0, 'no class on the page');
	check(Object.keys(html.style.props).length === 0, 'no colours set');
	check(body.style.visibility === '', 'the page shows');
	check(card.children.length === cardBefore.length &&
		card.children.every((c, i) => c === cardBefore[i]),
	'the card as it was');
};

if (expect === 'classic') {
	check(links.length === 0, 'classic: no CDE stylesheet');
	classic();
} else {
	const [, palPath, kind] = expect.split(':');
	check(links.length === 1 && links[0].href === 'css/cde.css' &&
		links[0].rel === 'stylesheet', 'cde: the CDE stylesheet is loaded');
	check(body.style.visibility === 'hidden', 'cde: hidden until it is');
	if (mode === 'noload') {
		advance(2500);
		check(body.style.visibility === '', 'noload: shown after a while');
		check(html.classList.size === 0, 'noload: Classic until it loads');
		links[0].onload();
		check(html.classList.contains('cde'), 'noload: CDE once it loads');
	} else if (mode === 'error') {
		links[0].onerror();
		check(body.style.visibility === '', 'error: the page shows');
		classic();
	} else {
		links[0].onload();
		check(body.style.visibility === '', 'cde: the page shows');
		check(html.classList.contains('cde') &&
			html.classList.contains('cde-' + kind), 'cde: classes cde, cde-' + kind);
		const pal = keyFile('[p]\n' + read(palPath)).p;
		let all = true;
		for (const slot of ['active', 'inactive', 'panel', 'window', 'text', 'select']) {
			for (const part of ['bg', 'fg', 'ts', 'bs']) {
				if (html.style.props[`--cde-${slot}-${part}`] !== pal[`${slot}_${part}`]) {
					print(`  ${slot}_${part}: ${html.style.props[`--cde-${slot}-${part}`]} != ${pal[`${slot}_${part}`]}`);
					all = false;
				}
			}
		}
		check(all, 'cde: the palette\'s colours');
		check(html.style.props['--cde-backdrop'] ===
			`url("file://${conf.likeos.backdrop_image}")`, 'cde: the backdrop');
		const [bar, client] = card.children;
		check(card.children.length === 2 && bar.className === 'cde-titlebar' &&
			client.className === 'cde-client', 'cde: frame with title bar and client area');
		check(bar.children.map(c => c.className).join(' ') ===
			'cde-menu cde-title cde-min cde-max', 'cde: the title bar\'s parts');
		check(bar.children[1].textContent === 'testbox', 'cde: titled with the host name');
		const kids = client.children;
		const sep = kids.indexOf(byId.submit) - 1;
		check(sep >= 0 && kids[sep].className === 'cde-sep', 'cde: a line above the button');
		check(cardBefore.every(c => c.parentNode === client),
			'cde: the card\'s parts in the client area');
		check(doc.getElementById('password').parentNode.parentNode === client,
			'cde: the entries kept');
	}
}
System.exit(failed ? 1 : 0);
