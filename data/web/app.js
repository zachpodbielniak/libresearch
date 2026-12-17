// SPDX-License-Identifier: AGPL-3.0-or-later
// libresearch progressive enhancements. Everything works without this
// file; it only adds niceties. Loaded as an external script so the
// Content-Security-Policy can forbid inline code.
(function () {
	"use strict";

	function searchBox() {
		return document.querySelector(".searchbox textarea[name=q]");
	}

	function escapeHtml(text) {
		return text.replace(/[&<>"']/g, function (c) {
			return { "&": "&amp;", "<": "&lt;", ">": "&gt;", "\"": "&quot;", "'": "&#39;" }[c];
		});
	}

	function looksLikeLql(text) {
		return /^\s*lql:/i.test(text) || /\|\s*[a-z_]+/.test(text) || text.indexOf("\n") >= 0;
	}

	function submit(form) {
		if (form.requestSubmit)
			form.requestSubmit();
		else
			form.submit();
	}

	// The search box is a textarea so LQL can span lines. It grows with its
	// text until the person drags its corner; after that their size stays.
	var autoHeight = 0;

	function fit(box) {
		if (autoHeight && Math.abs(box.offsetHeight - autoHeight) > 2)
			return;                       /* resized by hand: leave it */
		box.style.height = "auto";
		box.style.height = box.scrollHeight + (box.offsetHeight - box.clientHeight) + "px";
		autoHeight = box.offsetHeight;
	}

	function refresh(box) {
		box.classList.toggle("lql", looksLikeLql(box.value));
		fit(box);
	}

	// ------------------------------------------------------------------ LQL
	//
	// LQL in the search box (with "lql:" or "TEXT | command") and in the
	// /query editor is highlighted as it is typed and completed from
	// /query/assist (liblql's assist API, on the server). A <pre> over the
	// textarea shows the highlighted text while the textarea's own text is
	// transparent; every keystroke first shows the plain text there, and the
	// colours arrive with the answer, which also carries the completions,
	// the signature of the call being typed and the query's first problem.

	var BADGES = {
		"command": "cmd", "source": "src", "function": "fn", "field": "fld",
		"constant": "const", "keyword": "kw", "type": "type", "parameter-name": "param"
	};
	var popup = null;       /* one popup, shared */
	var active = null;      /* the editor showing it */
	var editors = [];

	function makePopup() {
		if (popup)
			return popup;
		popup = document.createElement("div");
		popup.className = "lql-popup";
		popup.hidden = true;
		popup.innerHTML = "<div class=\"lql-sig\"></div><ul class=\"lql-items\" role=\"listbox\"></ul>" +
		                  "<div class=\"lql-doc\"></div>";
		/* clicks pick an item without taking the focus from the textarea */
		popup.addEventListener("mousedown", function (event) {
			var item = event.target.closest(".lql-item");

			event.preventDefault();
			if (item && active)
				active.accept(Number(item.getAttribute("data-index")));
		});
		document.body.appendChild(popup);
		return popup;
	}

	function Editor(textarea, mode) {
		var self = this;

		this.ta = textarea;
		this.wrap = textarea.parentNode;
		this.pre = this.wrap.querySelector(".lql-overlay");
		this.mode = mode;
		this.status = mode === "query" ? document.getElementById("lql-status") : null;
		this.seq = 0;
		this.timer = 0;
		this.data = null;
		this.selected = 0;
		this.picked = false;    /* moved through the list: Enter accepts */
		this.wantPopup = false;

		textarea.addEventListener("input", function (event) { self.onInput(event); });
		textarea.addEventListener("scroll", function () { self.syncScroll(); });
		textarea.addEventListener("click", function () { self.hide(); });
		textarea.addEventListener("blur", function () {
			setTimeout(function () {
				if (document.activeElement !== self.ta)
					self.hide();
			}, 150);
		});
		window.addEventListener("resize", function () { self.syncStyle(); self.hide(); });
		if (window.ResizeObserver)
			new ResizeObserver(function () { self.syncStyle(); }).observe(textarea);

		if (this.isLive()) {
			this.setLive(true);
			/* the server already highlighted /query's text; ask for the rest */
			if (this.ta.value.trim() !== "")
				this.schedule();
		}
	}

	Editor.prototype.isLive = function () {
		return this.mode === "query" || looksLikeLql(this.ta.value);
	};

	/* the overlay takes the textarea's exact metrics, so text lines up */
	Editor.prototype.syncStyle = function () {
		var cs = window.getComputedStyle(this.ta);
		var pre = this.pre;
		var props = ["fontFamily", "fontSize", "fontWeight", "fontStyle", "letterSpacing", "wordSpacing",
		             "lineHeight", "tabSize", "textIndent", "paddingTop", "paddingBottom", "paddingLeft",
		             "borderTopWidth", "borderRightWidth", "borderBottomWidth", "borderLeftWidth",
		             "overflowWrap", "wordBreak"];
		var bars;
		var i;

		for (i = 0; i < props.length; i++)
			pre.style[props[i]] = cs[props[i]];
		pre.style.whiteSpace = "pre-wrap";
		/* a scrollbar narrows the textarea's text: narrow the overlay too */
		bars = this.ta.offsetWidth - this.ta.clientWidth -
		       parseFloat(cs.borderLeftWidth) - parseFloat(cs.borderRightWidth);
		pre.style.paddingRight = (parseFloat(cs.paddingRight) + Math.max(0, bars)) + "px";
		this.syncScroll();
	};

	Editor.prototype.syncScroll = function () {
		this.pre.scrollTop = this.ta.scrollTop;
		this.pre.scrollLeft = this.ta.scrollLeft;
	};

	Editor.prototype.setLive = function (live) {
		this.wrap.classList.toggle("lql-live", live);
		if (live) {
			this.syncStyle();
		} else {
			this.hide();
			this.showStatus(null);
		}
	};

	/* the plain text at once: colours follow from the server */
	Editor.prototype.renderPlain = function () {
		this.pre.innerHTML = escapeHtml(this.ta.value) + "\n";
		this.syncScroll();
	};

	Editor.prototype.onInput = function (event) {
		var live = this.isLive();

		this.setLive(live);
		if (!live)
			return;
		this.renderPlain();
		this.wantPopup = this.shouldPopup(event);
		this.schedule();
	};

	/* Pop up while a word is typed, after "|", "(", "," or ".", and after a
	 * stage's command and a space; keep it open while deleting. */
	Editor.prototype.shouldPopup = function (event) {
		var data = event && event.data ? event.data : "";
		var last = data.slice(-1);
		var before;

		if (event && event.inputType && event.inputType.indexOf("delete") === 0)
			return this.isOpen();
		if (/[A-Za-z0-9_]/.test(last) || "|(,.".indexOf(last) >= 0)
			return true;
		if (last === " ") {
			before = this.ta.value.slice(0, this.ta.selectionStart);
			return /[|(,]\s*$/.test(before) || /(^|\|)\s*[a-z_]+\s+$/.test(before);
		}
		return false;
	};

	Editor.prototype.schedule = function () {
		var self = this;

		clearTimeout(this.timer);
		this.timer = setTimeout(function () { self.fetch(); }, 50);
	};

	Editor.prototype.fetch = function () {
		var self = this;
		var text = this.ta.value;
		var seq = ++this.seq;
		var url = "/query/assist?mode=" + this.mode + "&pos=" + this.ta.selectionStart +
		          "&q=" + encodeURIComponent(text);

		window.fetch(url, { credentials: "same-origin", headers: { "Accept": "application/json" } })
			.then(function (response) { return response.ok ? response.json() : null; })
			.then(function (data) {
				/* a later keystroke wins */
				if (!data || seq !== self.seq || self.ta.value !== text)
					return;
				if (!data.lql) {
					self.setLive(false);
					return;
				}
				self.pre.innerHTML = data.html + "\n";
				self.syncScroll();
				self.showStatus(data.diagnostic);
				data.text = text;
				self.data = data;
				self.selected = 0;
				self.picked = false;
				if (self.wantPopup || self.isOpen())
					self.show();
			})
			.catch(function () { /* offline or refused: plain text stays */ });
	};

	Editor.prototype.showStatus = function (diagnostic) {
		if (!this.status)
			return;
		/* "expected ..., found end of query" while typing is not news */
		if (diagnostic && !diagnostic.at_end) {
			this.status.textContent = diagnostic.message;
			this.status.className = "lql-status error";
		} else {
			this.status.textContent = "";
			this.status.className = "lql-status";
		}
	};

	Editor.prototype.isOpen = function () {
		return active === this && popup && !popup.hidden;
	};

	Editor.prototype.hide = function () {
		if (active === this && popup)
			popup.hidden = true;
		if (active === this)
			active = null;
		this.wantPopup = false;
		this.picked = false;
	};

	/* Where the caret is on the page: measured in the overlay, which lays
	 * out exactly like the textarea. */
	Editor.prototype.caretRect = function () {
		var saved = this.pre.innerHTML;
		var mark;
		var rect;

		this.pre.innerHTML = escapeHtml(this.ta.value.slice(0, this.ta.selectionStart)) +
		                     "<span class=\"lql-mark\">​</span>";
		this.syncScroll();
		mark = this.pre.querySelector(".lql-mark");
		rect = mark ? mark.getBoundingClientRect() : this.ta.getBoundingClientRect();
		this.pre.innerHTML = saved;
		this.syncScroll();
		return rect;
	};

	Editor.prototype.show = function () {
		var d = this.data;
		var p = makePopup();
		var sig = p.querySelector(".lql-sig");
		var list = p.querySelector(".lql-items");
		var typed;
		var html = "";
		var rect;
		var top;
		var left;
		var i;

		if (!d || (d.completions.length === 0 && !d.signature)) {
			this.hide();
			return;
		}
		/* the call being typed, its current argument in bold */
		if (d.signature) {
			var label = escapeHtml(d.signature.label);
			var arg = d.signature.parameters[d.signature.active];

			if (arg) {
				var at = d.signature.label.indexOf(arg, d.signature.label.indexOf("("));

				if (at >= 0)
					label = escapeHtml(d.signature.label.slice(0, at)) + "<b>" + escapeHtml(arg) + "</b>" +
					        escapeHtml(d.signature.label.slice(at + arg.length));
			}
			sig.innerHTML = label;
		} else {
			sig.innerHTML = "";
		}
		/* the candidates, what is typed of each in bold */
		typed = d.text.slice(d.from, d.to);
		for (i = 0; i < d.completions.length; i++) {
			var c = d.completions[i];
			var name = escapeHtml(c.label);

			if (typed && c.label.toLowerCase().indexOf(typed.toLowerCase()) === 0)
				name = "<b>" + escapeHtml(c.label.slice(0, typed.length)) + "</b>" + escapeHtml(c.label.slice(typed.length));
			html += "<li class=\"lql-item\" role=\"option\" data-index=\"" + i + "\" aria-selected=\"" +
			        (i === this.selected) + "\"><span class=\"lql-badge k-" + c.kind + "\">" +
			        (BADGES[c.kind] || c.kind) + "</span><span class=\"lql-label\">" + name + "</span>" +
			        "<span class=\"lql-detail\">" + escapeHtml(c.detail || "") + "</span></li>";
		}
		list.innerHTML = html;
		this.showDoc();
		if (active && active !== this)
			active.hide();
		active = this;
		p.hidden = false;

		/* under the caret, inside the window */
		rect = this.caretRect();
		left = rect.left + window.scrollX;
		top = rect.bottom + window.scrollY + 4;
		if (left + p.offsetWidth > window.scrollX + document.documentElement.clientWidth - 8)
			left = Math.max(window.scrollX + 8, window.scrollX + document.documentElement.clientWidth - p.offsetWidth - 8);
		if (rect.bottom + p.offsetHeight + 8 > window.innerHeight && rect.top > p.offsetHeight + 8)
			top = rect.top + window.scrollY - p.offsetHeight - 4;
		p.style.left = left + "px";
		p.style.top = top + "px";
	};

	Editor.prototype.showDoc = function () {
		var c = this.data && this.data.completions[this.selected];
		var doc = popup.querySelector(".lql-doc");

		if (c)
			doc.textContent = c.documentation || "";
		else if (this.data && this.data.signature)
			doc.textContent = this.data.signature.documentation || "";
		else
			doc.textContent = "";
	};

	Editor.prototype.move = function (step) {
		var items = popup.querySelectorAll(".lql-item");

		if (items.length === 0)
			return;
		items[this.selected].setAttribute("aria-selected", "false");
		this.selected = (this.selected + step + items.length) % items.length;
		this.picked = true;
		items[this.selected].setAttribute("aria-selected", "true");
		items[this.selected].scrollIntoView({ block: "nearest" });
		this.showDoc();
	};

	/* Replaces the typed word with the candidate; the input event that
	 * follows asks for the next completions ("filter " -> fields). */
	Editor.prototype.accept = function (index) {
		var d = this.data;
		var c = d && d.completions[index];
		var done = false;

		if (!c)
			return;
		this.hide();
		this.ta.focus();
		this.ta.setSelectionRange(d.from, d.to);
		try {
			done = document.execCommand("insertText", false, c.insert);     /* keeps undo */
		} catch (e) {
			done = false;
		}
		if (!done) {
			this.ta.setRangeText(c.insert, d.from, d.to, "end");
			this.ta.dispatchEvent(new InputEvent("input", { data: c.insert, inputType: "insertText", bubbles: true }));
		}
	};

	/* Keys while the popup is open; TRUE when handled. Ctrl+Space opens it. */
	Editor.prototype.onKey = function (event) {
		if (event.key === " " && event.ctrlKey) {
			event.preventDefault();
			if (!this.isLive()) {
				this.setLive(true);
				this.renderPlain();
			}
			this.wantPopup = true;
			this.fetch();
			return true;
		}
		if (!this.isOpen())
			return false;
		switch (event.key) {
		case "ArrowDown":
			event.preventDefault();
			this.move(1);
			return true;
		case "ArrowUp":
			event.preventDefault();
			this.move(-1);
			return true;
		case "n":
		case "p":
			if (!event.ctrlKey)
				return false;
			event.preventDefault();
			this.move(event.key === "n" ? 1 : -1);
			return true;
		/* Enter accepts only a candidate picked with the arrows (or Ctrl+N /
		 * Ctrl+P): the popup opens while typing, and Enter must still run
		 * the query. Tab always accepts. */
		case "Enter":
		case "Tab":
			if (this.data.completions.length === 0 || event.shiftKey ||
			    (event.key === "Enter" && (!this.picked || event.ctrlKey || event.metaKey))) {
				this.hide();
				return false;
			}
			event.preventDefault();
			this.accept(this.selected);
			return true;
		case "Escape":
			event.preventDefault();
			this.hide();
			return true;
		case "ArrowLeft":
		case "ArrowRight":
		case "Home":
		case "End":
			this.hide();
			return false;
		default:
			return false;
		}
	}

	function editorFor(element) {
		var i;

		for (i = 0; i < editors.length; i++) {
			if (editors[i].ta === element)
				return editors[i];
		}
		return null;
	}

	// ---------------------------------------------------------- wiring up

	document.addEventListener("input", function (event) {
		if (event.target === searchBox())
			refresh(event.target);
	});

	document.addEventListener("DOMContentLoaded", function () {
		var box = searchBox();
		var editor = document.getElementById("lql-q");

		if (box) {
			refresh(box);
			if (box.parentNode.classList.contains("lql-input"))
				editors.push(new Editor(box, "search"));
		}
		if (editor && editor.parentNode.classList.contains("lql-input"))
			editors.push(new Editor(editor, "query"));
	});

	document.addEventListener("keydown", function (event) {
		var t = event.target;
		var editor = editorFor(t);

		/* the completion popup has the first say */
		if (editor && editor.onKey(event))
			return;
		/* search box: Enter searches, Shift+Enter adds a line */
		if (t === searchBox() && event.key === "Enter" && !event.shiftKey && !event.isComposing) {
			event.preventDefault();
			var list = document.getElementById("suggestions");
			if (list)
				list.innerHTML = "";
			if (t.value.trim() !== "")
				submit(t.form);
			return;
		}
		/* the /query editor: Enter (or Ctrl+Enter, Cmd+Enter) runs,
		 * Shift+Enter adds a line */
		if (t.id === "lql-q" && event.key === "Enter" && !event.shiftKey && !event.isComposing) {
			event.preventDefault();
			if (t.value.trim() !== "")
				submit(t.form);
		}
	});

	// LQL is completed by /query/assist: no search suggestions for it
	document.addEventListener("htmx:confirm", function (event) {
		var box = searchBox();

		if (box && event.target === box && looksLikeLql(box.value)) {
			event.preventDefault();
			var list = document.getElementById("suggestions");
			if (list)
				list.innerHTML = "";
		}
	});

	// "/" focuses the search box, Escape leaves it
	document.addEventListener("keydown", function (event) {
		var input = searchBox();
		var target = event.target;
		var typing = target && (target.tagName === "INPUT" || target.tagName === "TEXTAREA" ||
		                        target.tagName === "SELECT");

		if (!input || event.defaultPrevented)
			return;
		if (event.key === "/" && !typing) {
			event.preventDefault();
			input.focus();
			input.select();
		} else if (event.key === "Escape" && target === input) {
			input.blur();
			var list = document.getElementById("suggestions");
			if (list)
				list.innerHTML = "";
		}
	});

	// live theme and accent preview on the settings page
	document.addEventListener("change", function (event) {
		var t = event.target;
		if (t.name === "theme")
			document.documentElement.setAttribute("data-theme", t.value);
		else if (t.name === "accent")
			document.documentElement.setAttribute("data-accent", t.value);
	});

	// "Copy link" on reader pages: puts the button's data-copy on the
	// clipboard and says so on the button for a moment. The clipboard API
	// exists only on https and localhost; an instance reached over plain
	// http on the local network copies through a selection instead.
	function copySelected(text) {
		var area = document.createElement("textarea");
		var focused = document.activeElement;
		var copied = false;

		area.value = text;
		area.readOnly = true;
		area.className = "copy-source";
		document.body.appendChild(area);
		area.select();
		try {
			copied = document.execCommand("copy");
		} catch (e) {
			copied = false;
		}
		document.body.removeChild(area);
		if (focused && focused.focus)
			focused.focus();
		return copied;
	}

	function showCopied(button, copied) {
		var label = button.getAttribute("data-label") || button.textContent;

		button.setAttribute("data-label", label);
		button.textContent = copied ? "Copied" : "Could not copy";
		clearTimeout(button.copyTimer);
		button.copyTimer = setTimeout(function () { button.textContent = label; }, 2000);
	}

	document.addEventListener("DOMContentLoaded", function () {
		document.querySelectorAll("button[data-copy]").forEach(function (button) {
			button.hidden = false;
		});
	});

	document.addEventListener("click", function (event) {
		var button = event.target.closest ? event.target.closest("button[data-copy]") : null;
		var text;

		if (!button)
			return;
		text = button.getAttribute("data-copy");
		if (navigator.clipboard && window.isSecureContext)
			navigator.clipboard.writeText(text).then(function () {
				showCopied(button, true);
			}, function () {
				showCopied(button, copySelected(text));
			});
		else
			showCopied(button, copySelected(text));
	});

	// close the suggestion list when clicking elsewhere
	document.addEventListener("click", function (event) {
		var list = document.getElementById("suggestions");
		if (list && !list.contains(event.target) && event.target !== searchBox())
			list.innerHTML = "";
	});
})();
