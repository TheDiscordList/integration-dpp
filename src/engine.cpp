#include "engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace thediscordlist {

const char* to_string(publisher kind) noexcept {
	switch (kind) {
		case publisher::stats: return "stats";
		case publisher::heartbeat: return "heartbeat";
		case publisher::commands: return "commands";
	}
	return "unknown";
}

}

namespace thediscordlist::detail {

namespace {

std::optional<double> parse_number(const std::string& text) {
	if (text.empty()) {
		return std::nullopt;
	}
	char* end = nullptr;
	double value = std::strtod(text.c_str(), &end);
	if (end != text.c_str() + text.size() || !std::isfinite(value)) {
		return std::nullopt;
	}
	return value;
}

std::int64_t to_ms(std::chrono::seconds seconds) {
	return std::chrono::duration_cast<std::chrono::milliseconds>(seconds).count();
}

std::int64_t unix_now_ms() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string_view trim(std::string_view text) {
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
		text.remove_prefix(1);
	}
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
		text.remove_suffix(1);
	}
	return text;
}

post_result skipped(const char* reason) {
	return {false, 0, reason};
}

std::string explain(const std::string& reason, publisher kind) {
	if (reason == "not-found") {
		return "TheDiscordList does not know this bot id, or it belongs to a server listing (404). Check options.bot_id; "
			"the stats token is not the problem.";
	}
	if (reason == "conflict") {
		return "The listing is not configured for slash commands (409).";
	}
	if (reason == "cluster-count-unknown") {
		return "Heartbeats are off: the cluster count is not between 1 and 1024 with id < count, and a wrong "
			"cluster_count deletes sibling clusters server-side. Set options.cluster = {id, count}.";
	}
	return std::string("The ") + to_string(kind) + " publisher is disabled (" + reason + ").";
}

}

outcome classify(const response& r, std::int64_t unix_ms) {
	outcome o;
	o.status = r.status;
	if (r.status >= 200 && r.status < 300) {
		o.kind = outcome_kind::ok;
		o.body = nlohmann::json::parse(r.body, nullptr, false);
		if (o.body.is_discarded()) {
			o.body = nullptr;
		}
		return o;
	}
	switch (r.status) {
		case 401:
			o.kind = outcome_kind::auth;
			return o;
		case 403:
			o.kind = outcome_kind::plan;
			return o;
		// 404 is "unknown id, or the id belongs to a server listing", never "bad token".
		case 404:
		case 409:
			o.kind = outcome_kind::config;
			return o;
		case 429: {
			o.kind = outcome_kind::throttled;
			auto seconds = parse_number(r.retry_after);
			auto reset = parse_number(r.ratelimit_reset);
			double wait_ms = static_cast<double>(default_retry_after_ms);
			// The reset is wall-clock, and a host clock that runs behind stretches it.
			if (seconds && *seconds > 0) {
				wait_ms = *seconds * 1000;
			} else if (reset && *reset > 0) {
				wait_ms = std::max(wait_ms, *reset * 1000 - static_cast<double>(unix_ms));
			}
			o.retry_after_ms = std::llround(std::min(wait_ms, static_cast<double>(max_retry_after_ms)));
			return o;
		}
		// A timeout or "too early" may pass on a retry; any other 4xx would fail the same way.
		case 408:
		case 425:
			break;
		default:
			if (r.status >= 400 && r.status < 500) {
				o.kind = outcome_kind::payload;
				return o;
			}
			break;
	}
	o.kind = outcome_kind::transient;
	o.error = r.status == 0
		? (r.error.empty() ? std::string("Could not reach TheDiscordList.") : r.error)
		: "TheDiscordList responded " + std::to_string(r.status) + ".";
	return o;
}

std::int64_t backoff_ms(int attempt, double random01) {
	double base = std::min(static_cast<double>(backoff_base_ms) * std::pow(2.0, attempt), static_cast<double>(backoff_max_ms));
	return std::llround(base * (0.5 + random01 * 0.5));
}

std::optional<std::uint64_t> loaded_guilds(std::uint64_t cached, std::uint64_t listed, std::int64_t since_ready_ms,
	dpp::cache_policy_setting_t policy) {
	if (policy == dpp::cp_none) {
		return std::nullopt;
	}
	if (cached < listed && since_ready_ms < guild_load_limit_ms) {
		return std::nullopt;
	}
	return cached;
}

std::optional<std::uint64_t> total_guilds(const std::vector<shard_report>& shards) {
	if (shards.empty()) {
		return std::nullopt;
	}
	std::uint64_t total = 0;
	for (const auto& shard : shards) {
		if (!shard.guilds) {
			return std::nullopt;
		}
		total += *shard.guilds;
	}
	return total;
}

dpp::timer_callback_t one_shot(dpp::timer_callback_t stop, std::function<void()> fire) {
	return [stop = std::move(stop), fire = std::move(fire)](dpp::timer handle) {
		fire();
		stop(handle);
	};
}

std::string shard_status(bool connected, bool has_session) {
	if (connected) {
		return "ready";
	}
	// D++ resumes a dropped shard on its own, keeping the session id while it does.
	return has_session ? "resuming" : "connecting";
}

std::optional<std::int64_t> latency_ms(double websocket_ping_seconds) {
	// D++ reports 0 until the first heartbeat ACK; the key is omitted rather than sent as 0.
	if (!(websocket_ping_seconds > 0) || !std::isfinite(websocket_ping_seconds)) {
		return std::nullopt;
	}
	return std::min<std::int64_t>(std::llround(websocket_ping_seconds * 1000), max_latency_ms);
}

nlohmann::json stats_body(std::uint64_t server_count, std::uint32_t shard_count) {
	// shard_count is always sent: the server stores `shard_count ?? null`, so omitting it erases it.
	return {{"server_count", server_count}, {"shard_count", std::max<std::uint32_t>(shard_count, 1)}};
}

nlohmann::json heartbeat_body(const cluster_info& cluster, const std::vector<shard_report>& shards) {
	auto list = nlohmann::json::array();
	for (const auto& shard : shards) {
		nlohmann::json entry = {{"id", shard.id}, {"status", shard.status}};
		if (shard.latency_ms) {
			entry["latency_ms"] = *shard.latency_ms;
		}
		if (shard.guilds) {
			entry["guilds"] = *shard.guilds;
		}
		list.push_back(std::move(entry));
	}
	return {{"cluster", cluster.id}, {"cluster_count", cluster.count}, {"shards", std::move(list)}};
}

commands_payload commands_body(std::string_view discord_response, bool post_empty) {
	auto commands = nlohmann::json::parse(discord_response.begin(), discord_response.end(), nullptr, false);
	if (commands.is_discarded() || !commands.is_array()) {
		return {std::nullopt, "fetch-failed"};
	}
	if (commands.empty() && !post_empty) {
		return {std::nullopt, "empty"};
	}
	// Discord's own shape, forwarded untouched: the API accepts it as-is, nulls included.
	return {nlohmann::json{{"commands", std::move(commands)}}, ""};
}

std::optional<cluster_info> resolve_cluster(const std::optional<cluster_info>& configured, std::uint32_t cluster_id,
	std::uint32_t maxclusters) {
	cluster_info cluster = configured ? *configured : cluster_info{cluster_id, maxclusters};
	if (cluster.count < 1 || cluster.count > 1024 || cluster.id >= cluster.count) {
		return std::nullopt;
	}
	return cluster;
}

std::string clean_token(std::string_view token) {
	token = trim(token);
	if (token.substr(0, 7) == "Bearer ") {
		token = trim(token.substr(7));
	}
	return std::string(token);
}

std::string user_agent() {
	return std::string("TheDiscordList-dpp/") + version + " (+https://github.com/TheDiscordList/integration-dpp)";
}

std::multimap<std::string, std::string> request_headers(const std::string& token) {
	// Content-Type travels as the mimetype argument of dpp::cluster::request.
	return {{"Authorization", "Bearer " + token}, {"User-Agent", user_agent()}};
}

engine::engine(std::unique_ptr<host> h, options opts, std::optional<cluster_info> cluster, bool elected)
	: host_(std::move(h)), opts_(std::move(opts)), cluster_(cluster), elected_(elected),
	  heartbeat_interval_ms_(std::clamp(to_ms(opts_.heartbeat.interval), heartbeat_min_interval_ms, heartbeat_max_interval_ms)) {
	opts_.stats.min_gap = std::max(opts_.stats.min_gap, stats_min_gap_floor);
	// Under the gap it would spin on the unchanged-count skip.
	opts_.stats.interval = std::max(opts_.stats.interval, opts_.stats.min_gap);
}

template <class F>
void engine::locked(F&& body) {
	std::vector<std::function<void()>> calls;
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		try {
			body();
		} catch (const std::exception& e) {
			outbox_.emplace_back([this, what = std::string(e.what())] {
				host_->log(dpp::ll_error, "[thediscordlist] Unexpected error: " + what);
			});
		} catch (...) {
			outbox_.emplace_back([this] { host_->log(dpp::ll_error, "[thediscordlist] Unexpected error."); });
		}
		calls.swap(outbox_);
	}
	// User callbacks run outside the lock, and nothing they throw reaches D++.
	for (auto& call : calls) {
		try {
			call();
		} catch (const std::exception& e) {
			host_->log(dpp::ll_error, std::string("[thediscordlist] A callback threw: ") + e.what());
		} catch (...) {
			host_->log(dpp::ll_error, "[thediscordlist] A callback threw.");
		}
	}
}

void engine::defer(std::function<void()> call) {
	outbox_.push_back(std::move(call));
}

void engine::log(dpp::loglevel level, const std::string& message) {
	defer([this, level, message] { host_->log(level, "[thediscordlist] " + message); });
}

void engine::warn_once(const std::string& key, const std::string& message) {
	if (warned_.insert(key).second) {
		log(dpp::ll_warning, message);
	}
}

void engine::finish(const result_callback& done, const post_result& result) {
	if (done) {
		defer([done, result] { done(result); });
	}
}

void engine::schedule(state& s, std::int64_t delay_ms, tick_fn tick) {
	if (stopped_) {
		return;
	}
	clear(s);
	std::weak_ptr<engine> weak = weak_from_this();
	state* target = &s;
	auto generation = s.generation;
	s.timer = host_->schedule(std::max<std::int64_t>(delay_ms, 0), [weak, target, generation, tick] {
		if (auto self = weak.lock()) {
			self->locked([&] {
				if (target->generation != generation) {
					return;
				}
				target->timer = 0;
				(self.get()->*tick)();
			});
		}
	});
}

void engine::clear(state& s) {
	if (s.timer != 0) {
		host_->cancel(s.timer);
	}
	s.timer = 0;
	++s.generation;
}

void engine::send(state& s, const std::string& path, const std::string& body, bool heartbeat, std::int64_t next_tick_ms,
	then_fn then, int attempt, bool waited) {
	if (stopped_) {
		then(skipped("stopped"));
		return;
	}
	// Heartbeats have their own limiter, so they neither set nor obey the suspension: a dropped
	// stats post is a stale number, a dropped heartbeat is a false "down" on the public status page.
	// A retry that waited out the window goes through: D++ timers can fire up to a second early.
	if (!heartbeat && !waited && host_->now_ms() < suspended_until_) {
		then(react(s, outcome{}));
		return;
	}

	std::weak_ptr<engine> weak = weak_from_this();
	state* target = &s;
	host_->send(path, body, [weak, target, path, body, heartbeat, next_tick_ms, then, attempt](const response& r) {
		auto self = weak.lock();
		if (!self) {
			return;
		}
		self->locked([&] {
			auto now = self->host_->now_ms();
			auto result = classify(r, unix_now_ms());
			bool throttled = result.kind == outcome_kind::throttled;
			std::int64_t wait = 0;
			if (throttled) {
				wait = result.retry_after_ms + std::llround(self->host_->random() * retry_jitter_ms);
				if (!heartbeat) {
					self->suspended_until_ = now + wait;
				}
			}
			if ((throttled || result.kind == outcome_kind::transient) && attempt + 1 < max_attempts) {
				// A 429 is retried once its wait is over, anything else after a backoff.
				auto delay = throttled ? wait : backoff_ms(attempt, self->host_->random());
				// A retry that would outlast the next tick is dropped: that tick carries fresher data.
				if (next_tick_ms <= 0 || delay < next_tick_ms) {
					self->host_->schedule(delay, [weak, target, path, body, heartbeat, next_tick_ms, then, attempt, throttled] {
						if (auto again = weak.lock()) {
							again->locked([&] {
								again->send(*target, path, body, heartbeat, next_tick_ms, then, attempt + 1, throttled);
							});
						}
					});
					return;
				}
			}
			then(self->react(*target, result));
		});
	});
}

post_result engine::react(state& s, const outcome& o) {
	if (s.kind == publisher::commands) {
		switch (o.kind) {
			case outcome_kind::transient:
			case outcome_kind::throttled:
			case outcome_kind::dropped:
			case outcome_kind::plan:
				retry_commands();
				break;
			default:
				clear(s);
				break;
		}
	}
	switch (o.kind) {
		case outcome_kind::ok:
			s.plan_until = 0;
			if (s.kind == publisher::heartbeat) {
				retune(o.body);
			}
			if (opts_.on_posted) {
				defer([cb = opts_.on_posted, kind = s.kind, status = o.status] { cb(kind, status); });
			}
			return {true, o.status, ""};

		case outcome_kind::dropped:
			return skipped("suspended");

		case outcome_kind::payload:
			// The publisher stays enabled: the next tick may carry valid data.
			report_once(s, o.status, std::string("TheDiscordList rejected the ") + to_string(s.kind) + " payload (" +
				std::to_string(o.status) + ").");
			return {false, o.status, ""};

		case outcome_kind::auth:
			log(dpp::ll_error, "TheDiscordList rejected the stats token (401). Every publisher is disabled until a "
				"manual post re-arms it.");
			for (auto* each : {&stats_, &heartbeat_, &commands_}) {
				disable(*each, 401, "unauthorized", true);
			}
			return {false, 401, ""};

		case outcome_kind::plan:
			// Not a disable: the plan can change mid-run, and noticing must not need a restart.
			s.plan_until = host_->now_ms() + plan_reprobe_ms;
			report_once(s, 403, std::string("The ") + to_string(s.kind) +
				" endpoint needs a higher plan (heartbeats need Gold). Reprobing every 30 minutes.");
			return {false, 403, "plan"};

		case outcome_kind::config:
			disable(s, o.status, o.status == 409 ? "conflict" : "not-found");
			return {false, o.status, ""};

		case outcome_kind::throttled:
			return {false, 429, "throttled"};

		case outcome_kind::transient:
			emit_error(s, o.status, o.error, true);
			return {false, o.status, ""};
	}
	return {};
}

void engine::disable(state& s, int status, const std::string& reason, bool quiet) {
	clear(s);
	if (s.disabled) {
		return;
	}
	s.disabled = reason;
	if (!quiet) {
		log(dpp::ll_warning, explain(reason, s.kind));
	}
	if (opts_.on_disabled) {
		defer([cb = opts_.on_disabled, kind = s.kind, status, reason] { cb(kind, status, reason); });
	}
}

void engine::report_once(state& s, int status, const std::string& message) {
	if (s.reported.insert(status).second) {
		emit_error(s, status, message, false);
	}
}

void engine::emit_error(state& s, int status, const std::string& message, bool retryable) {
	log(dpp::ll_warning, std::string(to_string(s.kind)) + ": " + message);
	if (opts_.on_error) {
		defer([cb = opts_.on_error, error = publisher_error{s.kind, status, retryable, message}] { cb(error); });
	}
}

void engine::start_heartbeat() {
	locked([&] { begin_heartbeat(); });
}

void engine::begin_heartbeat() {
	if (stopped_ || heartbeat_started_ || !opts_.heartbeat.enabled) {
		return;
	}
	heartbeat_started_ = true;
	// Every beat deletes the cluster rows numbered >= cluster_count, with their history.
	// A guessed count would wipe the siblings, so an unknown one means silence.
	if (!cluster_) {
		disable(heartbeat_, 0, "cluster-count-unknown");
		return;
	}
	schedule(heartbeat_, 0, &engine::heartbeat_tick);
}

void engine::start() {
	locked([&] { begin(); });
}

std::string engine::bot_id() {
	return application_id_.empty() ? host_->bot_id() : application_id_;
}

void engine::begin() {
	if (stopped_ || started_) {
		return;
	}
	if (bot_id().empty()) {
		return resolve_bot_id();
	}
	started_ = true;
	if (cluster_) {
		log(dpp::ll_info, "Publishing as cluster " + std::to_string(cluster_->id) + " of " +
			std::to_string(cluster_->count) + ".");
	}
	begin_heartbeat();
	if (opts_.stats.enabled && elected_) {
		schedule(stats_, stats_first_post_delay_ms, &engine::stats_tick);
	}
	if (opts_.commands.enabled && elected_) {
		schedule(commands_, commands_delay_ms, &engine::commands_tick);
	}
}

// D++ only keeps the bot user's id, which differs from the application id on older bots, and
// TheDiscordList would answer those with a 404 that disables the publisher.
void engine::resolve_bot_id() {
	if (resolving_bot_id_) {
		return;
	}
	resolving_bot_id_ = true;
	std::weak_ptr<engine> weak = weak_from_this();
	host_->fetch_application_id([weak](std::optional<std::string> id, const std::string& error) {
		auto self = weak.lock();
		if (!self) {
			return;
		}
		self->locked([&] {
			self->resolving_bot_id_ = false;
			if (id && !id->empty()) {
				self->application_id_ = *id;
				return self->begin();
			}
			self->warn_once("no-application-id", "Could not fetch the application id from Discord, so nothing is posted "
				"yet (" + error + "). Retrying every minute; options.bot_id skips this.");
			self->host_->schedule(stats_remeasure_ms, [weak] {
				if (auto again = weak.lock()) {
					again->start();
				}
			});
		});
	});
}

void engine::guild_changed() {
	locked([&] {
		if (!started_ || !opts_.stats.enabled || !elected_ || stats_.disabled) {
			return;
		}
		// Trailing debounce, hard-capped at min_gap so a join storm cannot starve the post.
		auto now = host_->now_ms();
		if (debounce_cap_ == 0) {
			debounce_cap_ = now + to_ms(opts_.stats.min_gap);
		}
		schedule(stats_, std::min(now + to_ms(opts_.stats.debounce), debounce_cap_) - now, &engine::stats_tick);
	});
}

void engine::beat_now() {
	locked([&] {
		auto now = host_->now_ms();
		if (!heartbeat_started_ || heartbeat_.disabled || beat_soon_ || now < heartbeat_.plan_until) {
			return;
		}
		// Coalesced into the pending one, since moving that back would let a long burst starve the
		// heartbeat, and never sooner than heartbeat_soon_gap_ms after the previous beat.
		beat_soon_ = true;
		auto since = last_beat_at_ ? now - *last_beat_at_ : heartbeat_soon_gap_ms;
		schedule(heartbeat_, std::max<std::int64_t>(1000, heartbeat_soon_gap_ms - since), &engine::heartbeat_tick);
	});
}

void engine::post(publisher kind, result_callback done) {
	locked([&] {
		switch (kind) {
			case publisher::stats:
				stats_.disabled.reset();
				publish_stats(true, std::move(done));
				break;
			case publisher::heartbeat:
				heartbeat_.disabled.reset();
				beat(true, std::move(done));
				break;
			case publisher::commands:
				commands_.disabled.reset();
				publish_commands(std::move(done));
				break;
		}
	});
}

void engine::stop() {
	locked([&] {
		stopped_ = true;
		clear(stats_);
		clear(heartbeat_);
		clear(commands_);
	});
}

void engine::stats_tick() {
	publish_stats(false, {});
}

void engine::publish_stats(bool manual, result_callback done) {
	debounce_cap_ = 0;
	if (!manual && stats_.disabled) {
		return finish(done, skipped("disabled"));
	}
	if (!elected_) {
		return finish(done, skipped("not-elected"));
	}
	if (stats_.in_flight) {
		return finish(done, skipped("in-flight"));
	}

	auto now = host_->now_ms();
	auto interval = to_ms(opts_.stats.interval);
	auto min_gap = to_ms(opts_.stats.min_gap);
	if (!manual && now < stats_.plan_until) {
		schedule(stats_, stats_.plan_until - now, &engine::stats_tick);
		return finish(done, skipped("plan"));
	}
	// A hard floor that manual posts, join storms and mass reconnects all route through.
	if (last_post_at_ != 0 && now < last_post_at_ + min_gap) {
		schedule(stats_, last_post_at_ + min_gap - now, &engine::stats_tick);
		return finish(done, skipped("min-gap"));
	}

	auto id = bot_id();
	if (id.empty()) {
		warn_once("no-bot-id", "The bot id is not known yet. Pass options.bot_id, or wait for the first shard to be ready.");
		schedule(stats_, stats_remeasure_ms, &engine::stats_tick);
		return finish(done, skipped("no-bot-id"));
	}
	auto count = host_->server_count();
	if (!count) {
		warn_once("unmeasurable", "The server count is not known yet, so stats are waiting. That is normal while shards "
			"start; a bot running more than one cluster, or with the guild cache off, must pass options.server_count "
			"returning the bot-wide total.");
		schedule(stats_, stats_remeasure_ms, &engine::stats_tick);
		return finish(done, skipped("unmeasurable"));
	}

	auto shard_count = host_->shard_count();
	// The server treats an unchanged count as a no-op, so re-sending one only spends rate budget.
	if (count == last_count_ && shard_count == last_shard_count_ && now < last_post_at_ + stats_force_after_ms) {
		schedule(stats_, interval, &engine::stats_tick);
		return finish(done, skipped("unchanged"));
	}

	last_post_at_ = now;
	stats_.in_flight = true;
	send(stats_, "/bots/" + id + "/stats", stats_body(*count, shard_count).dump(), false, interval,
		[this, count, shard_count, interval, done](const post_result& result) {
			stats_.in_flight = false;
			if (result.ok) {
				last_count_ = count;
				last_shard_count_ = shard_count;
			}
			if (started_ && opts_.stats.enabled && !stats_.disabled) {
				schedule(stats_, interval, &engine::stats_tick);
			}
			finish(done, result);
		});
}

void engine::heartbeat_tick() {
	beat_soon_ = false;
	beat(false, {});
}

void engine::beat(bool manual, result_callback done) {
	if (!cluster_) {
		return finish(done, skipped("cluster-count-unknown"));
	}
	if (!manual && heartbeat_.disabled) {
		return finish(done, skipped("disabled"));
	}
	if (heartbeat_.in_flight) {
		return finish(done, skipped("in-flight"));
	}

	auto id = bot_id();
	auto shards = id.empty() ? std::vector<shard_report>{} : host_->shards();
	// Before login. The API requires at least one shard.
	if (shards.empty()) {
		if (!manual && heartbeat_started_) {
			schedule_next_beat();
		}
		return finish(done, skipped(id.empty() ? "no-bot-id" : "no-shards"));
	}

	heartbeat_.in_flight = true;
	last_beat_at_ = host_->now_ms();
	bool suspended = *last_beat_at_ < heartbeat_.plan_until;
	send(heartbeat_, "/bots/" + id + "/heartbeat", heartbeat_body(*cluster_, shards).dump(), true,
		heartbeat_interval_ms_, [this, manual, suspended, done](const post_result& result) {
			heartbeat_.in_flight = false;
			// A manual beat revives a loop that died with a disable or sits out a plan suspension.
			if (heartbeat_started_ && !heartbeat_.disabled && (!manual || suspended || heartbeat_.timer == 0)) {
				schedule_next_beat();
			}
			finish(done, result);
		});
}

void engine::schedule_next_beat() {
	beat_soon_ = false;
	std::int64_t delay = heartbeat_interval_ms_ + std::llround(host_->random() * heartbeat_jitter_ms);
	schedule(heartbeat_, std::max(delay, heartbeat_.plan_until - host_->now_ms()), &engine::heartbeat_tick);
}

void engine::retune(const nlohmann::json& body) {
	// The cadence follows next_beat_within_seconds, so a server-side change to the grace
	// window retunes existing installs without a release.
	if (!body.is_object()) {
		return;
	}
	auto seconds = body.find("next_beat_within_seconds");
	if (seconds == body.end() || !seconds->is_number() || seconds->get<double>() <= 0) {
		return;
	}
	heartbeat_interval_ms_ = std::clamp<std::int64_t>(std::llround(seconds->get<double>() * 1000 / 3),
		heartbeat_min_interval_ms, heartbeat_max_interval_ms);
}

void engine::commands_tick() {
	publish_commands({});
}

// The only cadence commands have: they post once on success, because they change on deploy and a
// deploy is a restart.
void engine::retry_commands() {
	if (opts_.commands.enabled && !commands_.disabled) {
		schedule(commands_, commands_retry_ms, &engine::commands_tick);
	}
}

void engine::publish_commands(result_callback done) {
	if (commands_.disabled) {
		return finish(done, skipped("disabled"));
	}
	if (!elected_) {
		return finish(done, skipped("not-elected"));
	}
	if (host_->now_ms() < commands_.plan_until) {
		retry_commands();
		return finish(done, skipped("plan"));
	}
	if (commands_.in_flight) {
		return finish(done, skipped("in-flight"));
	}
	auto id = bot_id();
	if (id.empty()) {
		return finish(done, skipped("no-bot-id"));
	}

	commands_.in_flight = true;
	std::weak_ptr<engine> weak = weak_from_this();
	host_->fetch_commands(id, [weak, id, done](std::optional<std::string> raw, const std::string& error) {
		auto self = weak.lock();
		if (!self) {
			return;
		}
		self->locked([&] {
			auto& s = self->commands_;
			s.in_flight = false;
			if (!raw) {
				self->emit_error(s, 0, "Could not fetch the global application commands from Discord: " + error, false);
				self->retry_commands();
				return self->finish(done, skipped("fetch-failed"));
			}
			auto payload = commands_body(*raw, self->opts_.commands.post_empty);
			if (!payload.body) {
				if (payload.skipped == "fetch-failed") {
					self->emit_error(s, 0, "Discord returned an unreadable command list.", false);
					self->retry_commands();
				}
				return self->finish(done, {false, 0, payload.skipped});
			}
			s.in_flight = true;
			auto* engine = self.get();
			self->send(s, "/bots/" + id + "/commands", payload.body->dump(), false, commands_retry_ms,
				[engine, done](const post_result& result) {
					engine->commands_.in_flight = false;
					engine->finish(done, result);
				});
		});
	});
}

}
