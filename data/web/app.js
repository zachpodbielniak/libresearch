// SPDX-License-Identifier: AGPL-3.0-or-later
// libresearch progressive enhancements. Everything works without this
// file; it only adds niceties. Loaded as an external script so the
// Content-Security-Policy can forbid inline code.
(function () {
	"use strict";

	// "/" focuses the search box, Escape leaves it
	document.addEventListener("keydown", function (event) {
		var input = document.querySelector("input[type=search]");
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
		if (list && !list.contains(event.target) && event.target.type !== "search")
			list.innerHTML = "";
	});
})();
