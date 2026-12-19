local Version = {}

local function trim(text)
	return (text:gsub("^%s+", ""):gsub("%s+$", ""))
end

local function is_windows()
	return package.config:sub(1, 1) == "\\"
end

local function run_git(repo_dir, args)
	local redirect = is_windows() and " 2>nul" or " 2>/dev/null"
	local handle = io.popen('git --no-optional-locks -C "' .. repo_dir .. '" ' .. args .. redirect, "r")
	if not handle then
		return nil
	end
	local output = trim(handle:read("*a") or "")
	handle:close()
	if output == "" then
		return nil
	end
	return output:match("^([^\r\n]+)")
end

local function read_repo_info(repo_dir)
	local tag = run_git(repo_dir, "describe --tags --exact-match HEAD")
	local describe = run_git(repo_dir, "describe --tags --always --dirty --abbrev=7")
	local sha = run_git(repo_dir, "rev-parse --short=7 HEAD")
	if sha and not sha:match("^%x+$") then
		sha = nil
	end
	local branch = run_git(repo_dir, "rev-parse --abbrev-ref HEAD")
	if branch == "HEAD" then
		branch = nil
	end
	local subject = run_git(repo_dir, "log -1 --format=%s")
	local committed_at = run_git(repo_dir, "log -1 --format=%cI")
	local dirty_status = run_git(repo_dir, "status --porcelain --untracked-files=no")
	return {
		tag = tag,
		describe = describe,
		sha = sha,
		branch = branch,
		subject = subject,
		committed_at = committed_at,
		dirty = dirty_status ~= nil,
	}
end

function Version.Collect(selenite, options)
	options = options or {}
	local repo_dir = options.repo_dir or "."
	local info = read_repo_info(repo_dir)
	local base = tostring(selenite.version or "unknown")
	local module_sha = options.module_sha
	if module_sha and #module_sha > 7 then
		module_sha = module_sha:sub(1, 7)
	end
	local display = base
	if info.tag then
		local stripped = info.tag:gsub("^v", "")
		if info.tag ~= base and stripped ~= base then
			display = info.tag
		end
	elseif info.sha then
		display = base .. "+" .. info.sha .. (info.dirty and ".dirty" or "")
	end
	return {
		base = base,
		display = display,
		tag = info.tag,
		tagged = info.tag ~= nil,
		describe = info.describe,
		sha = info.sha,
		branch = info.branch,
		subject = info.subject,
		committed_at = info.committed_at,
		dirty = info.dirty,
		module_source = options.module_source,
		module_sha = module_sha,
	}
end

return Version
