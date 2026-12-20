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

	const parallaxRoot = document.querySelector("[data-parallax-root]");
	if (parallaxRoot) {
		const parallaxLayers = Array.from(parallaxRoot.querySelectorAll("[data-parallax]"));
		const reducedMotion = window.matchMedia ? window.matchMedia("(prefers-reduced-motion: reduce)") : null;
		let parallaxTicking = false;
		function applyParallax() {
			parallaxTicking = false;
			const offset = reducedMotion && reducedMotion.matches ? 0 : window.scrollY || window.pageYOffset || 0;
			parallaxLayers.forEach(function (layer) {
				const factor = parseFloat(layer.getAttribute("data-parallax")) || 0;
				layer.style.transform = "translate3d(0, " + (offset * factor).toFixed(2) + "px, 0)";
			});
		}
		function requestParallax() {
			if (!parallaxTicking) {
				parallaxTicking = true;
				window.requestAnimationFrame(applyParallax);
			}
		}
		window.addEventListener("scroll", requestParallax, { passive: true });
		if (reducedMotion) {
			if (reducedMotion.addEventListener) {
				reducedMotion.addEventListener("change", requestParallax);
			} else if (reducedMotion.addListener) {
				reducedMotion.addListener(requestParallax);
			}
		}
		applyParallax();
	}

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

	const chatRoot = document.querySelector("[data-chat-root]");
	if (chatRoot) {
		const chatMessages = chatRoot.querySelector("[data-chat-messages]");
		const chatForm = chatRoot.querySelector("[data-chat-form]");
		const chatInput = chatRoot.querySelector("[data-chat-input]");
		const chatSend = chatRoot.querySelector("[data-chat-send]");
		const chatName = chatRoot.querySelector("[data-chat-name]");
		const chatConnection = chatRoot.querySelector("[data-chat-connection]");
		const chatClients = chatRoot.querySelector("[data-chat-clients]");
		const chatHint = chatRoot.querySelector("[data-chat-hint]");
		const chatCount = chatRoot.querySelector("[data-chat-count]");
		let chatSocket = null;
		let chatClientId = null;
		let chatRetry = 1000;
		let chatRetryTimer = null;
		let chatClosedByPage = false;

		function chatSetState(state, label) {
			chatRoot.setAttribute("data-chat-state", state);
			if (chatConnection) {
				chatConnection.textContent = label;
			}
		}

		function chatSetHint(text) {
			if (chatHint) {
				chatHint.textContent = text;
			}
		}

		function chatScroll(force) {
			if (!chatMessages) {
				return;
			}
			const nearBottom = chatMessages.scrollHeight - chatMessages.scrollTop - chatMessages.clientHeight < 80;
			if (force || nearBottom) {
				chatMessages.scrollTop = chatMessages.scrollHeight;
			}
		}

		function chatClearEmpty() {
			if (!chatMessages) {
				return;
			}
			const empty = chatMessages.querySelector("[data-chat-empty]");
			if (empty) {
				empty.remove();
			}
		}

		function chatAppendSystem(text) {
			if (!chatMessages) {
				return;
			}
			chatClearEmpty();
			const row = document.createElement("p");
			row.className = "chat-system";
			row.textContent = text;
			chatMessages.appendChild(row);
			chatScroll(false);
		}

		function chatFormatTime(iso) {
			const date = new Date(iso);
			if (Number.isNaN(date.getTime())) {
				return "";
			}
			return date.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
		}

		function chatAppendMessage(message) {
			if (!chatMessages) {
				return;
			}
			chatClearEmpty();
			const article = document.createElement("article");
			article.className = "chat-message";
			if (message.client === chatClientId) {
				article.setAttribute("data-own", "true");
			}
			if (message.client !== undefined && message.client !== null) {
				article.setAttribute("data-client", String(message.client));
			}
			const head = document.createElement("div");
			head.className = "chat-message-head";
			const author = document.createElement("span");
			author.className = "chat-author";
			author.textContent = message.name || "guest";
			const time = document.createElement("span");
			time.className = "chat-time";
			time.textContent = chatFormatTime(message.at);
			head.appendChild(author);
			head.appendChild(time);
			const body = document.createElement("p");
			body.className = "chat-text";
			body.textContent = message.text || "";
			article.appendChild(head);
			article.appendChild(body);
			chatMessages.appendChild(article);
			chatScroll(message.client === chatClientId);
		}

		function chatRenderHistory(history) {
			if (!chatMessages) {
				return;
			}
			chatMessages.textContent = "";
			if (Array.isArray(history)) {
				history.forEach(chatAppendMessage);
			}
		}

		function chatUpdateNames(client, name) {
			if (!chatMessages) {
				return;
			}
			chatMessages.querySelectorAll("[data-client]").forEach(function (item) {
				if (item.getAttribute("data-client") === String(client)) {
					const author = item.querySelector(".chat-author");
					if (author) {
						author.textContent = name;
					}
				}
			});
		}

		function chatSendFrame(payload) {
			if (!chatSocket || chatSocket.readyState !== WebSocket.OPEN) {
				return false;
			}
			chatSocket.send(JSON.stringify(payload));
			return true;
		}

		function chatSetEnabled(enabled) {
			if (chatInput) {
				chatInput.disabled = !enabled;
			}
			if (chatSend) {
				chatSend.disabled = !enabled;
			}
		}

		function chatNameValue() {
			const value = chatName && chatName.value ? chatName.value.trim() : "";
			return value === "" ? "guest" : value.slice(0, 24);
		}

		function chatConnect() {
			if (chatSocket && (chatSocket.readyState === WebSocket.OPEN || chatSocket.readyState === WebSocket.CONNECTING)) {
				return;
			}
			window.clearTimeout(chatRetryTimer);
			const protocol = window.location.protocol === "https:" ? "wss:" : "ws:";
			const url = protocol + "//" + window.location.host + "/ws/chat";
			chatSetState("connecting", "Connecting to /ws/chat...");
			chatSetHint("Connecting to /ws/chat...");
			chatSetEnabled(false);
			let socket;
			try {
				socket = new WebSocket(url);
			} catch (error) {
				chatSetState("offline", "WebSocket unavailable");
				chatSetHint("This browser could not open a WebSocket.");
				return;
			}
			chatSocket = socket;
			socket.addEventListener("open", function () {
				chatRetry = 1000;
				chatSetState("online", "Connected");
				chatSetHint("Connected as " + chatNameValue() + ".");
				chatSetEnabled(true);
				chatSendFrame({ type: "join", name: chatNameValue() });
			});
			socket.addEventListener("message", function (event) {
				let frame;
				try {
					frame = JSON.parse(event.data);
				} catch (error) {
					return;
				}
				if (!frame || typeof frame !== "object") {
					return;
				}
				if (frame.type === "welcome") {
					chatClientId = frame.client;
					chatRenderHistory(frame.history);
					if (chatClients) {
						chatClients.textContent = String(frame.clients || 0);
					}
					chatAppendSystem("Connected to /ws/chat as " + chatNameValue() + ".");
				} else if (frame.type === "message") {
					chatAppendMessage(frame);
				} else if (frame.type === "name") {
					chatUpdateNames(frame.client, frame.name || "guest");
					if (frame.client === chatClientId && chatName) {
						chatName.value = frame.name || "guest";
					}
				} else if (frame.type === "presence") {
					if (chatClients) {
						chatClients.textContent = String(frame.clients || 0);
					}
				} else if (frame.type === "error") {
					chatAppendSystem("Server: " + (frame.message || "request rejected"));
				}
			});
			socket.addEventListener("close", function () {
				chatSocket = null;
				chatSetEnabled(false);
				if (chatClosedByPage) {
					return;
				}
				const delay = chatRetry;
				chatSetState("reconnecting", "Reconnecting...");
				chatSetHint("Connection lost. Reconnecting in " + Math.round(delay / 1000) + "s...");
				chatRetryTimer = window.setTimeout(function () {
					chatRetry = Math.min(chatRetry * 2, 10000);
					chatConnect();
				}, delay);
			});
			socket.addEventListener("error", function () {
				chatSetHint("WebSocket error. Waiting for reconnect...");
			});
		}

		if (chatName) {
			let stored = "";
			try {
				stored = localStorage.getItem("selenite-chat-name") || "";
			} catch (error) {}
			if (stored) {
				chatName.value = stored.slice(0, 24);
			}
			chatName.addEventListener("change", function () {
				const name = chatNameValue();
				chatName.value = name;
				try {
					localStorage.setItem("selenite-chat-name", name);
				} catch (error) {}
				if (chatSendFrame({ type: "join", name: name })) {
					chatSetHint("Connected as " + name + ".");
					chatAppendSystem("You are now " + name + ".");
				}
			});
			chatName.addEventListener("keydown", function (event) {
				if (event.key === "Enter") {
					event.preventDefault();
					chatName.blur();
				}
			});
		}

		if (chatInput) {
			chatInput.addEventListener("input", function () {
				if (chatCount) {
					chatCount.textContent = String(chatInput.value.length);
				}
			});
		}

		if (chatForm) {
			chatForm.addEventListener("submit", function (event) {
				event.preventDefault();
				if (!chatInput) {
					return;
				}
				const text = chatInput.value.trim();
				if (text === "") {
					return;
				}
				if (!chatSendFrame({ type: "message", text: text })) {
					chatSetHint("Not connected. Waiting for reconnect...");
					return;
				}
				chatInput.value = "";
				if (chatCount) {
					chatCount.textContent = "0";
				}
				chatInput.focus();
			});
		}

		window.addEventListener("pagehide", function () {
			chatClosedByPage = true;
			window.clearTimeout(chatRetryTimer);
			if (chatSocket) {
				chatSocket.close();
			}
		});

		chatConnect();
	}
})();
