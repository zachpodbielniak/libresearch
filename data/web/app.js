// SPDX-License-Identifier: AGPL-3.0-or-later
// libresearch progressive enhancements. Everything works without this
// file; it only adds niceties. Loaded as an external script so the
// Content-Security-Policy can forbid inline code.
(function () {
	"use strict";

	function searchBox() {
		return document.querySelector(".searchbox textarea[name=q]");
	}

	// The search box is a textarea so LQL can span lines. It grows with its
	// text until the person drags its corner; after that their size stays.
	var autoHeight = 0;

	function looksLikeLql(text) {
		return /^\s*lql:/i.test(text) || /\|\s*[a-z_]+/.test(text) || text.indexOf("\n") >= 0;
	}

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

	document.addEventListener("input", function (event) {
		if (event.target === searchBox())
			refresh(event.target);
	});

	document.addEventListener("DOMContentLoaded", function () {
		var box = searchBox();

		if (box)
			refresh(box);
	});

	document.addEventListener("keydown", function (event) {
		var t = event.target;

		/* search box: Enter searches, Shift+Enter adds a line */
		if (t === searchBox() && event.key === "Enter" && !event.shiftKey && !event.isComposing) {
			event.preventDefault();
			var list = document.getElementById("suggestions");
			if (list)
				list.innerHTML = "";
			if (t.value.trim() !== "")
				t.form.requestSubmit ? t.form.requestSubmit() : t.form.submit();
			return;
		}
		/* the /query editor: Ctrl+Enter (or Cmd+Enter) runs */
		if (t.id === "lql-q" && event.key === "Enter" && (event.ctrlKey || event.metaKey)) {
			event.preventDefault();
			t.form.requestSubmit ? t.form.requestSubmit() : t.form.submit();
		}
	});

	// "/" focuses the search box, Escape leaves it
	document.addEventListener("keydown", function (event) {
		var input = searchBox();
		var target = event.target;
		var typing = target && (target.tagName === "INPUT" || target.tagName === "TEXTAREA" ||
		                        target.tagName === "SELECT");

		if (!input)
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

	// close the suggestion list when clicking elsewhere
	document.addEventListener("click", function (event) {
		var list = document.getElementById("suggestions");
		if (list && !list.contains(event.target) && event.target !== searchBox())
			list.innerHTML = "";
	});
})();
