(function () {
	const root = document.documentElement;
	const themeButtons = Array.from(document.querySelectorAll("[data-theme-toggle]"));

	function updateThemeLabels(theme) {
		const label = theme === "dark" ? "Switch to light theme" : "Switch to dark theme";
		themeButtons.forEach(function (button) {
			button.setAttribute("aria-label", label);
			button.setAttribute("title", label);
		});
	}

	function setTheme(theme) {
		root.setAttribute("data-theme", theme);
		try {
			localStorage.setItem("selenite-theme", theme);
		} catch (error) {}
		updateThemeLabels(theme);
	}

	updateThemeLabels(root.getAttribute("data-theme") === "dark" ? "dark" : "light");

	themeButtons.forEach(function (button) {
		button.addEventListener("click", function () {
			const next = root.getAttribute("data-theme") === "dark" ? "light" : "dark";
			setTheme(next);
		});
	});

	const body = document.body;
	const sidebarToggle = document.querySelector("[data-sidebar-toggle]");
	const sidebarBackdrop = document.querySelector("[data-sidebar-close]");

	function setSidebar(open) {
		body.classList.toggle("sidebar-open", open);
		if (sidebarToggle) {
			sidebarToggle.setAttribute("aria-expanded", open ? "true" : "false");
		}
	}

	if (sidebarToggle) {
		sidebarToggle.addEventListener("click", function () {
			setSidebar(!body.classList.contains("sidebar-open"));
		});
	}

	if (sidebarBackdrop) {
		sidebarBackdrop.addEventListener("click", function () {
			setSidebar(false);
		});
	}

	document.querySelectorAll(".sidebar-link").forEach(function (link) {
		link.addEventListener("click", function () {
			if (window.innerWidth <= 960) {
				setSidebar(false);
			}
		});
	});

	window.addEventListener("resize", function () {
		if (window.innerWidth > 960) {
			setSidebar(false);
		}
	});

	document.querySelectorAll("[data-copy]").forEach(function (button) {
		button.addEventListener("click", function () {
			const container = button.closest(".code-block, .code-window");
			const code = container ? container.querySelector("code") : null;
			if (!code) {
				return;
			}
			const text = code.innerText || code.textContent || "";
			const original = button.textContent;
			function markDone(label) {
				button.textContent = label;
				window.setTimeout(function () {
					button.textContent = original;
				}, 1400);
			}
			function fallbackCopy() {
				const area = document.createElement("textarea");
				area.value = text;
				area.setAttribute("readonly", "");
				area.style.position = "fixed";
				area.style.opacity = "0";
				document.body.appendChild(area);
				area.select();
				let ok = false;
				try {
					ok = document.execCommand("copy");
				} catch (error) {
					ok = false;
				}
				document.body.removeChild(area);
				markDone(ok ? "Copied" : "Failed");
			}
			if (navigator.clipboard && navigator.clipboard.writeText) {
				navigator.clipboard.writeText(text).then(function () {
					markDone("Copied");
				}, fallbackCopy);
			} else {
				fallbackCopy();
			}
		});
	});

	const tocLinks = Array.from(document.querySelectorAll(".toc-link"));
	if (tocLinks.length > 0) {
		const headingLinks = [];
		tocLinks.forEach(function (link) {
			const id = link.getAttribute("href").slice(1);
			const heading = document.getElementById(id);
			if (heading) {
				headingLinks.push({ heading: heading, link: link });
			}
		});
		let ticking = false;
		const topbar = document.querySelector(".topbar");
		function updateToc() {
			ticking = false;
			const threshold = (topbar ? topbar.getBoundingClientRect().height : 0) + 32;
			let active = null;
			if (headingLinks.length > 0) {
				active = headingLinks[0];
				for (let i = 0; i < headingLinks.length; i++) {
					if (headingLinks[i].heading.getBoundingClientRect().top <= threshold) {
						active = headingLinks[i];
					} else {
						break;
					}
				}
			}
			tocLinks.forEach(function (link) {
				link.classList.toggle("is-active", active !== null && link === active.link);
			});
		}
		window.addEventListener("scroll", function () {
			if (!ticking) {
				ticking = true;
				window.requestAnimationFrame(updateToc);
			}
		}, { passive: true });
		updateToc();
	}

	const modal = document.querySelector("[data-search-modal]");
	const searchInput = modal ? modal.querySelector("[data-search-input]") : null;
	const searchResults = modal ? modal.querySelector("[data-search-results]") : null;
	const searchTriggers = Array.from(document.querySelectorAll("[data-search-open]"));
	let searchIndex = null;
	let searchLoading = false;
	let searchFailed = false;
	let resultButtons = [];
	let selectedIndex = -1;
	let lastFocused = null;

	function updateSelection() {
		resultButtons.forEach(function (button, index) {
			const selected = index === selectedIndex;
			button.classList.toggle("is-selected", selected);
			button.setAttribute("aria-selected", selected ? "true" : "false");
			if (selected) {
				button.scrollIntoView({ block: "nearest" });
			}
		});
	}

	function appendHighlighted(parent, text, query) {
		if (!query) {
			parent.textContent = text;
			return;
		}
		const lowerText = text.toLowerCase();
		const lowerQuery = query.toLowerCase();
		let cursor = 0;
		while (cursor < text.length) {
			const found = lowerText.indexOf(lowerQuery, cursor);
			if (found === -1) {
				parent.appendChild(document.createTextNode(text.slice(cursor)));
				break;
			}
			if (found > cursor) {
				parent.appendChild(document.createTextNode(text.slice(cursor, found)));
			}
			const mark = document.createElement("mark");
			mark.textContent = text.slice(found, found + query.length);
			parent.appendChild(mark);
			cursor = found + query.length;
		}
	}

	function makeExcerpt(text, query) {
		const lowerText = text.toLowerCase();
		const lowerQuery = query.toLowerCase();
		const found = query ? lowerText.indexOf(lowerQuery) : -1;
		let start = 0;
		if (found > 60) {
			start = found - 60;
		}
		let excerpt = text.slice(start, start + 170).trim();
		if (start > 0) {
			excerpt = "..." + excerpt;
		}
		if (start + 170 < text.length) {
			excerpt = excerpt + "...";
		}
		return excerpt;
	}

	function renderSearchMessage(message) {
		resultButtons = [];
		selectedIndex = -1;
		if (!searchResults) {
			return;
		}
		searchResults.textContent = "";
		const empty = document.createElement("div");
		empty.className = "search-empty";
		empty.textContent = message;
		searchResults.appendChild(empty);
	}

	function renderSearchResults(query) {
		if (!searchResults) {
			return;
		}
		if (searchLoading) {
			renderSearchMessage("Loading search index...");
			return;
		}
		if (searchFailed) {
			renderSearchMessage("Search index is unavailable. Is the server still running?");
			return;
		}
		if (!searchIndex) {
			renderSearchMessage("Type to search the documentation.");
			return;
		}
		const trimmed = query.trim();
		const lower = trimmed.toLowerCase();
		let records = [];
		if (lower === "") {
			records = searchIndex.slice(0, 6).map(function (record) {
				return { record: record, score: 0 };
			});
		} else {
			searchIndex.forEach(function (record) {
				let score = 0;
				const title = record.title.toLowerCase();
				const section = record.section.toLowerCase();
				const text = record.text.toLowerCase();
				const headings = (record.headings || []).join(" ").toLowerCase();
				if (title === lower) {
					score += 160;
				} else if (title.indexOf(lower) !== -1) {
					score += 100;
				}
				if (section.indexOf(lower) !== -1) {
					score += 30;
				}
				if (headings.indexOf(lower) !== -1) {
					score += 45;
				}
				if (text.indexOf(lower) !== -1) {
					score += 15;
				}
				if (score > 0) {
					records.push({ record: record, score: score });
				}
			});
			records.sort(function (a, b) {
				if (b.score !== a.score) {
					return b.score - a.score;
				}
				return a.record.title.localeCompare(b.record.title);
			});
			records = records.slice(0, 12);
		}
		resultButtons = [];
		selectedIndex = -1;
		searchResults.textContent = "";
		if (records.length === 0) {
			const empty = document.createElement("div");
			empty.className = "search-empty";
			empty.textContent = 'No matches for "' + trimmed + '".';
			searchResults.appendChild(empty);
			return;
		}
		if (lower === "") {
			const hint = document.createElement("div");
			hint.className = "search-empty";
			hint.style.padding = "10px 14px 6px";
			hint.style.textAlign = "left";
			hint.textContent = "Quick links. Type to search all " + searchIndex.length + " pages.";
			searchResults.appendChild(hint);
		}
		records.forEach(function (entry) {
			const record = entry.record;
			const button = document.createElement("button");
			button.type = "button";
			button.className = "search-result";
			button.setAttribute("role", "option");
			button.setAttribute("aria-selected", "false");
			button.dataset.href = record.link;
			const titleRow = document.createElement("div");
			titleRow.className = "search-result-title";
			const title = document.createElement("span");
			title.textContent = record.title;
			const section = document.createElement("span");
			section.className = "search-result-section";
			section.textContent = record.section;
			titleRow.appendChild(title);
			titleRow.appendChild(section);
			const excerpt = document.createElement("div");
			excerpt.className = "search-result-excerpt";
			const text = lower === "" ? (record.text || "").slice(0, 180) : makeExcerpt(record.text || "", trimmed);
			appendHighlighted(excerpt, text, lower === "" ? "" : trimmed);
			button.appendChild(titleRow);
			button.appendChild(excerpt);
			button.addEventListener("mouseenter", function () {
				selectedIndex = resultButtons.indexOf(button);
				updateSelection();
			});
			searchResults.appendChild(button);
			resultButtons.push(button);
		});
		if (resultButtons.length > 0) {
			selectedIndex = 0;
			updateSelection();
		}
	}

	function loadSearchIndex() {
		if (searchLoading || searchIndex) {
			return;
		}
		searchLoading = true;
		searchFailed = false;
		if (searchInput && modal && !modal.hidden) {
			renderSearchResults(searchInput.value);
		}
		fetch("/api/search.json")
			.then(function (response) {
				if (!response.ok) {
					throw new Error("search index status " + response.status);
				}
				return response.json();
			})
			.then(function (data) {
				searchIndex = Array.isArray(data) ? data : [];
				searchLoading = false;
				if (searchInput && modal && !modal.hidden) {
					renderSearchResults(searchInput.value);
				}
			})
			.catch(function () {
				searchLoading = false;
				searchFailed = true;
				if (searchInput && modal && !modal.hidden) {
					renderSearchResults(searchInput.value);
				}
			});
	}

	function openSearch() {
		if (!modal || !searchInput) {
			return;
		}
		lastFocused = document.activeElement;
		modal.hidden = false;
		body.classList.add("search-open");
		searchInput.value = "";
		if (searchIndex) {
			renderSearchResults("");
		} else {
			renderSearchMessage("Loading search index...");
			loadSearchIndex();
		}
		window.setTimeout(function () {
			searchInput.focus();
		}, 0);
	}

	function closeSearch() {
		if (!modal || modal.hidden) {
			return;
		}
		modal.hidden = true;
		body.classList.remove("search-open");
		if (lastFocused && typeof lastFocused.focus === "function") {
			lastFocused.focus();
		}
	}

	searchTriggers.forEach(function (trigger) {
		trigger.addEventListener("click", openSearch);
	});

	if (modal) {
		modal.addEventListener("click", function (event) {
			const target = event.target;
			if (target instanceof Element && target.closest("[data-search-close]")) {
				closeSearch();
			}
		});
	}

	if (searchResults) {
		searchResults.addEventListener("click", function (event) {
			const target = event.target;
			if (!(target instanceof Element)) {
				return;
			}
			const button = target.closest(".search-result");
			if (button && button.dataset.href) {
				window.location.href = button.dataset.href;
			}
		});
	}

	if (searchInput) {
		searchInput.addEventListener("input", function () {
			renderSearchResults(searchInput.value);
		});
		searchInput.addEventListener("keydown", function (event) {
			if (event.key === "ArrowDown") {
				event.preventDefault();
				if (resultButtons.length > 0) {
					selectedIndex = (selectedIndex + 1) % resultButtons.length;
					updateSelection();
				}
			} else if (event.key === "ArrowUp") {
				event.preventDefault();
				if (resultButtons.length > 0) {
					selectedIndex = (selectedIndex - 1 + resultButtons.length) % resultButtons.length;
					updateSelection();
				}
			} else if (event.key === "Enter") {
				event.preventDefault();
				if (selectedIndex >= 0 && resultButtons[selectedIndex]) {
					const href = resultButtons[selectedIndex].dataset.href;
					if (href) {
						window.location.href = href;
					}
				}
			} else if (event.key === "Escape") {
				event.preventDefault();
				closeSearch();
			}
		});
	}

	document.addEventListener("keydown", function (event) {
		const target = event.target;
		const typing = target instanceof HTMLElement && (target.tagName === "INPUT" || target.tagName === "TEXTAREA" || target.isContentEditable);
		if (event.key === "Escape") {
			if (modal && !modal.hidden) {
				closeSearch();
				return;
			}
			if (body.classList.contains("sidebar-open")) {
				setSidebar(false);
				return;
			}
		}
		if ((event.key === "k" || event.key === "K") && (event.ctrlKey || event.metaKey)) {
			event.preventDefault();
			openSearch();
			return;
		}
		if (event.key === "/" && !typing && !event.ctrlKey && !event.metaKey && !event.altKey) {
			event.preventDefault();
			openSearch();
		}
	});

	const statusPanel = document.querySelector("[data-status-panel]");
	if (statusPanel) {
		const statusEndpoint = statusPanel.getAttribute("data-status-endpoint") || "/api/status";
		const stateLabels = {
			starting: "Starting",
			checking: "Checking",
			idle: "Up to date",
			pulling: "Pulling",
			waiting_ci: "Waiting for CI",
			downloading: "Fetching CI artifact",
			building: "Rebuilding module",
			restarting: "Restarting",
			ci_failed: "CI failed",
			error: "Update error",
			unavailable: "Updater offline",
			offline: "Status unavailable",
		};

		function statusText(selector, value) {
			const element = statusPanel.querySelector(selector);
			if (element) {
				element.textContent = value === undefined || value === null || value === "" ? "unknown" : String(value);
			}
		}

		function formatChecked(value) {
			if (!value) {
				return "unknown";
			}
			const time = Date.parse(value);
			if (Number.isNaN(time)) {
				return String(value);
			}
			const seconds = Math.max(0, Math.floor((Date.now() - time) / 1000));
			if (seconds < 5) {
				return "just now";
			}
			if (seconds < 60) {
				return seconds + "s ago";
			}
			if (seconds < 3600) {
				return Math.floor(seconds / 60) + "m ago";
			}
			if (seconds < 86400) {
				return Math.floor(seconds / 3600) + "h ago";
			}
			return Math.floor(seconds / 86400) + "d ago";
		}

		function updateStatusPanel(data) {
			const version = data && data.version ? data.version : {};
			const updater = data && data.updater ? data.updater : {};
			const ci = updater.ci || {};
			const moduleInfo = updater.module || {};
			const available = updater.available !== false;
			const state = available ? (updater.state || "idle") : "unavailable";
			statusPanel.setAttribute("data-state", state);
			statusText("[data-status-state]", stateLabels[state] || state);
			statusText("[data-status-message]", available ? updater.message || "Idle" : "Updater status is unavailable");
			statusText("[data-status-version]", version.display);
			const commitParts = [];
			if (version.sha) {
				commitParts.push(version.sha);
			}
			if (version.branch) {
				commitParts.push("on " + version.branch);
			}
			if (version.dirty) {
				commitParts.push("(dirty)");
			}
			statusText("[data-status-commit]", commitParts.length > 0 ? commitParts.join(" ") : "unknown");
			const moduleSource = version.module_source || moduleInfo.source || "local";
			const moduleSha = version.module_sha || moduleInfo.sha || "";
			statusText("[data-status-module]", moduleSha ? moduleSource + " " + moduleSha : moduleSource);
			let ciLabel = "No CI data";
			if (ci.status) {
				const status = String(ci.status);
				const conclusion = ci.conclusion ? String(ci.conclusion) : "";
				ciLabel = status === "completed" ? conclusion || "completed" : status;
				if (ci.short) {
					ciLabel += " " + ci.short;
				}
			}
			const ciElement = statusPanel.querySelector("[data-status-ci]");
			if (ciElement) {
				ciElement.textContent = ciLabel;
				if (ci.url && /^https?:\/\//.test(ci.url)) {
					ciElement.setAttribute("href", ci.url);
					ciElement.setAttribute("target", "_blank");
					ciElement.setAttribute("rel", "noopener");
				} else {
					ciElement.removeAttribute("href");
					ciElement.removeAttribute("target");
					ciElement.removeAttribute("rel");
				}
			}
			statusText("[data-status-checked]", formatChecked(updater.checked_at || updater.updated_at));
		}

		function pollStatus() {
			fetch(statusEndpoint, { cache: "no-store" })
				.then(function (response) {
					if (!response.ok) {
						throw new Error("status " + response.status);
					}
					return response.json();
				})
				.then(updateStatusPanel)
				.catch(function () {
					statusPanel.setAttribute("data-state", "offline");
					statusText("[data-status-state]", stateLabels.offline);
					statusText("[data-status-message]", "The status endpoint did not respond");
				});
		}

		pollStatus();
		window.setInterval(function () {
			if (!document.hidden) {
				pollStatus();
			}
		}, 5000);
	}
})();
