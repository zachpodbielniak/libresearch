# Themes, bangs and lenses

## Themes

Default `ui.theme: catppuccin-mocha`, `ui.accent: mauve`. Visitors choose on `/settings` (live preview; stored in an HttpOnly cookie). The server writes `<html data-theme="NAME" data-accent="ACCENT">`, so no script and no flash.

Built in: `catppuccin-mocha`, `catppuccin-macchiato`, `catppuccin-frappe`, `catppuccin-latte`, `system` (Latte/Mocha by OS preference), `dark`, `light`, `gruvbox`, `nord`, `tokyo-night`.

Accents (the 14 Catppuccin names): rosewater flamingo pink mauve red maroon peach yellow green teal sky sapphire blue lavender.

A theme defines 26 roles in one selector:

```css
:root[data-theme="my-theme"] {
	--rosewater: #f5e0dc; --flamingo: #f2cdcd; --pink: #f5c2e7; --mauve: #cba6f7;
	--red: #f38ba8; --maroon: #eba0ac; --peach: #fab387; --yellow: #f9e2af;
	--green: #a6e3a1; --teal: #94e2d5; --sky: #89dceb; --sapphire: #74c7ec;
	--blue: #89b4fa; --lavender: #b4befe;
	--text: #cdd6f4; --subtext1: #bac2de; --subtext0: #a6adc8;
	--overlay2: #9399b2; --overlay1: #7f849c; --overlay0: #6c7086;
	--surface2: #585b70; --surface1: #45475a; --surface0: #313244;
	--base: #1e1e2e; --mantle: #181825; --crust: #11111b;
	color-scheme: dark;
}
```

Roles in use: `base` page, `mantle` bars/cards, `surface0/1` inputs/borders, `text`/`subtext*`/`overlay*` text, `blue` links, `lavender` visited, `green`/`peach`/`red`/`yellow` engine states, `crust` on accent buttons.

Add one: `~/.config/libresearch/themes/NAME.css` (`[a-z0-9-]`; restart or SIGHUP), a module `LrsThemeProvider`, or `data/web/themes/NAME.css` in the source tree. Later sources replace earlier ones of the same name. Inline styles are forbidden by the CSP; themes are stylesheets.

## Bangs

`!trigger` anywhere in the query; first known bang wins and is removed; unknown `!words` stay as text.

- Redirecting: `url` with `{query}` (encoded) / `{query_raw}` → `redirect` (303 in the UI).
- Selecting: `category` and/or `engines` → the search runs in libresearch.
- A lone `!` → "lucky": redirect to the first result.

Built-ins include `!w !wt !aw !man !aur !gh !gl !cb !so !mdn !arxiv !yt !osm !hn !r !imdbs !ddg !sp !b !g` (redirects) and `!img/!i !vid/!v !news/!n !code/!c !github !gitlab !codeberg !trending !fj !forgejo !venture !ghr !rs !py !js !pkg !wiki !imdb !tv !movie !reddit !lyrics !line !genius !lrc !books !ol !mb` (inside libresearch). `libresearch bangs` lists the instance's set.

```yaml
bangs:
  - { trigger: aw, name: ArchWiki, url: "https://wiki.archlinux.org/index.php?search={query}" }
  - { trigger: rs, name: Rust, category: code, engines: [crates, github] }
```
A configured trigger replaces a built-in one.

## Lenses

Domain rules applied after merging; a rule matches the domain and its subdomains.

```yaml
lenses:
  block: [pinterest.com, quora.com]
  boost: { wikipedia.org: 1.5, en.wikipedia.org: 2, archlinux.org: 1.3 }   # 0 < f <= 10; most specific wins
  rewrite: { reddit.com: old.reddit.com, twitter.com: nitter.example.org }  # exact or www. host only
```
Visitors add personal blocks on `/settings` (cookie, ≤64 domains; never affects others). Domains are normalized (`*.www.Example.org/` → `example.org`). Module `LrsResultFilter`s run after the lens.

## LQL highlighting

LQL text (search box, `/query`, examples) is coloured by `--lql-*` variables, one per token kind (`--lql-command`, `--lql-function`, `--lql-string`, `--lql-pipe`, ...), which `main.css` maps onto palette roles (mauve, blue, green, sapphire, ...). Themes need nothing extra; to restyle a kind set its variable in the theme selector, e.g. `:root[data-theme="x"] { --lql-pipe: var(--peach); }`.
