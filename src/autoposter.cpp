#include "engine.h"

#include <algorithm>
#include <atomic>
#include <random>
#include <shared_mutex>
#include <unordered_map>

namespace thediscordlist {

namespace {

/** Above this, numshards is D++ 10.1's NO_SHARDS sentinel for a gateway-less cluster. */
constexpr std::uint32_t max_shards = 65536;

std::string header(const dpp::http_request_completion_t& http, const char* name) {
	auto found = http.headers.find(name);
	return found == http.headers.end() ? std::string() : found->second;
}

class dpp_host final : public detail::host {
public:
	dpp_host(dpp::cluster& bot, std::string token, const options& opts, std::optional<cluster_info> cluster)
		: bot_(bot), token_(std::move(token)), base_url_(opts.base_url), bot_id_(opts.bot_id),
		  server_count_(opts.server_count), cluster_(cluster), random_(std::random_device{}()) {
		while (!base_url_.empty() && base_url_.back() == '/') {
			base_url_.pop_back();
		}
	}

	std::int64_t now_ms() override {
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	double random() override {
		std::lock_guard<std::mutex> lock(random_mutex_);
		return std::uniform_real_distribution<double>(0.0, 1.0)(random_);
	}

	// D++ timers tick once a second, so every delay rounds up to whole seconds.
	std::uint64_t schedule(std::int64_t delay_ms, std::function<void()> fn) override {
		dpp::cluster* bot = &bot_;
		auto seconds = static_cast<std::uint64_t>(std::max<std::int64_t>(1, (delay_ms + 999) / 1000));
		return bot_.start_timer(detail::one_shot([bot](dpp::timer handle) { bot->stop_timer(handle); }, std::move(fn)), seconds);
	}

	// D++ 10.0's stop_timer() unlinks the first timer due in the same second, whichever that is, so
	// a timer only ever stops itself. The engine's generation check mutes a cancelled one.
	void cancel(std::uint64_t) override {
	}

	// dpp::cluster::request has no per-request timeout (only the cluster-wide one, which
	// also governs Discord calls), so a one-shot timer races the response.
	void send(const std::string& path, const std::string& body, std::function<void(const detail::response&)> done) override {
		dpp::cluster* bot = &bot_;
		auto settled = std::make_shared<std::atomic<bool>>(false);
		bot_.start_timer(detail::one_shot([bot](dpp::timer handle) { bot->stop_timer(handle); }, [settled, done] {
			if (settled->exchange(true)) {
				return;
			}
			detail::response r;
			r.error = "No response from TheDiscordList within 10 seconds.";
			done(r);
		}), detail::request_timeout_seconds);

		bot_.request(base_url_ + path, dpp::m_post, [settled, done](const dpp::http_request_completion_t& http) {
			if (settled->exchange(true)) {
				return;
			}
			detail::response r;
			if (http.error == dpp::h_success && http.status >= 100) {
				r.status = http.status;
				r.body = http.body;
				r.retry_after = header(http, "retry-after");
				r.ratelimit_reset = header(http, "x-ratelimit-reset");
			} else {
				r.error = "Could not reach TheDiscordList (D++ http_error " + std::to_string(static_cast<int>(http.error)) + ").";
			}
			done(r);
		}, body, detail::content_type, detail::request_headers(token_));
	}

	std::string bot_id() override {
		return bot_id_;
	}

	void fetch_application_id(std::function<void(std::optional<std::string>, const std::string&)> done) override {
		bot_.current_application_get([done](const dpp::confirmation_callback_t& result) {
			if (result.is_error() || !std::holds_alternative<dpp::application>(result.value)) {
				done(std::nullopt, result.get_error().message);
				return;
			}
			done(std::get<dpp::application>(result.value).id.str(), "");
		});
	}

	std::optional<std::uint64_t> server_count() override {
		if (server_count_) {
			try {
				return server_count_();
			} catch (...) {
				return std::nullopt;
			}
		}
		// The guild cache is process-wide, so it is the bot-wide total only with one cluster.
		if (cluster_ && cluster_->count == 1) {
			return detail::total_guilds(shards());
		}
		return std::nullopt;
	}

	std::uint32_t shard_count() override {
		auto total = bot_.numshards;
		return total == 0 || total > max_shards ? 1 : total;
	}

	std::vector<detail::shard_report> shards() override {
		std::vector<detail::shard_report> out;
		auto total = bot_.numshards;
		if (total == 0 || total > max_shards || bot_.maxclusters == 0) {
			return out;
		}

		std::unordered_map<std::uint32_t, std::uint64_t> guilds;
		{
			auto* cache = dpp::get_guild_cache();
			std::shared_lock<std::shared_mutex> lock(cache->get_mutex());
			for (const auto& entry : cache->get_container()) {
				++guilds[entry.second->shard_id];
			}
		}

		// get_shard() takes the cluster's shard lock; iterating get_shards() would not.
		// Shards this cluster owns but has not created yet (staggered startup) read "connecting".
		for (std::uint32_t id = bot_.cluster_id; id < total; id += bot_.maxclusters) {
			detail::shard_report report;
			report.id = id;
			if (auto* shard = bot_.get_shard(id)) {
				bool connected = shard->is_connected();
				report.status = detail::shard_status(connected, !shard->sessionid.empty());
				report.latency_ms = detail::latency_ms(shard->websocket_ping);
				if (connected) {
					report.guilds = loaded_guilds(id, guilds[id]);
				}
			} else {
				report.status = detail::shard_status(false, false);
			}
			out.push_back(std::move(report));
		}
		return out;
	}

	// Not global_commands_get(), which addresses bot.me.id rather than the application. And the
	// raw REST body, not dpp::slashcommand::to_json(): that one turns a null
	// default_member_permissions into "0" (admins only) and numeric choices into strings.
	void fetch_commands(const std::string& application_id,
		std::function<void(std::optional<std::string>, const std::string&)> done) override {
		dpp::cluster* bot = &bot_;
		bot_.post_rest(API_PATH "/applications", application_id, "commands", dpp::m_get, "",
			[bot, done](nlohmann::json&, const dpp::http_request_completion_t& http) {
				dpp::confirmation_callback_t result(bot, dpp::confirmation(), http);
				if (result.is_error()) {
					done(std::nullopt, result.get_error().message);
					return;
				}
				done(http.body, "");
			});
	}

	void log(dpp::loglevel level, const std::string& message) override {
		bot_.log(level, message);
	}

	void shard_ready(std::uint32_t id, std::uint64_t listed) {
		std::lock_guard<std::mutex> lock(ready_mutex_);
		ready_[id] = {listed, now_ms()};
	}

private:
	struct ready_shard {
		std::uint64_t listed;
		std::int64_t at_ms;
	};

	std::optional<std::uint64_t> loaded_guilds(std::uint32_t id, std::uint64_t cached) {
		std::lock_guard<std::mutex> lock(ready_mutex_);
		auto ready = ready_.find(id);
		// Absent when this poster was constructed after the shard's READY.
		auto seen = ready == ready_.end() ? ready_shard{0, 0} : ready->second;
		return detail::loaded_guilds(cached, seen.listed, now_ms() - seen.at_ms, bot_.cache_policy.guild_policy);
	}

	dpp::cluster& bot_;
	std::string token_;
	std::string base_url_;
	std::string bot_id_;
	std::function<std::optional<std::uint64_t>()> server_count_;
	std::optional<cluster_info> cluster_;
	std::mutex random_mutex_;
	std::mt19937_64 random_;
	std::mutex ready_mutex_;
	std::unordered_map<std::uint32_t, ready_shard> ready_;
};

}

struct autoposter::impl {
	std::shared_ptr<detail::engine> engine;
};

autoposter::autoposter(dpp::cluster& bot, std::string token, options opts) : impl_(std::make_unique<impl>()) {
	token = detail::clean_token(token);
	if (token.empty()) {
		bot.log(dpp::ll_warning, "[thediscordlist] No stats token supplied; auto-posting is disabled.");
		return;
	}
	// D++ writes header values as they are, line breaks included.
	if (std::any_of(token.begin(), token.end(), [](char c) { return c < '!' || c > '~'; })) {
		bot.log(dpp::ll_warning, "[thediscordlist] The stats token contains whitespace or characters that are not plain "
			"ASCII; auto-posting is disabled. Copy it again from the listing's manage page.");
		return;
	}
	if ((bot.intents & dpp::i_guilds) == 0) {
		bot.log(dpp::ll_warning, "[thediscordlist] dpp::i_guilds is missing from the intents, so the guild cache "
			"never changes and the reported server count will silently drift.");
	}

	auto cluster = detail::resolve_cluster(opts.cluster, bot.cluster_id, bot.maxclusters);
	bool elected = (opts.cluster ? opts.cluster->id : bot.cluster_id) == 0;
	bool has_bot_id = !opts.bot_id.empty();

	auto host = std::make_unique<dpp_host>(bot, std::move(token), opts, cluster);
	// Owned by the engine, so it lives as long as weak.lock() succeeds.
	auto* shards = host.get();
	impl_->engine = std::make_shared<detail::engine>(std::move(host), std::move(opts), cluster, elected);
	std::weak_ptr<detail::engine> weak = impl_->engine;

	// With an explicit bot id the heartbeat starts now, so a booting bot reads "connecting".
	if (has_bot_id) {
		impl_->engine->start_heartbeat();
	}

	// Never detached: they go quiet with the engine.
	auto attach = [bot = &bot, weak, shards] {
		bot->on_ready([weak, shards](const dpp::ready_t& event) {
			if (auto engine = weak.lock()) {
				shards->shard_ready(event.shard_id, event.guild_count);
				engine->start();
				engine->beat_now();
			}
		});
		bot->on_resumed([weak](const dpp::resumed_t&) {
			if (auto engine = weak.lock()) {
				engine->beat_now();
			}
		});
		bot->on_guild_create([weak](const dpp::guild_create_t&) {
			if (auto engine = weak.lock()) {
				engine->guild_changed();
			}
		});
		bot->on_guild_delete([weak](const dpp::guild_delete_t&) {
			if (auto engine = weak.lock()) {
				engine->guild_changed();
			}
		});
	};
	if (bot.me.id.empty()) {
		attach();
		return;
	}

	// Constructed after the first READY: on_ready will not fire again until a reconnect. It may well
	// be running now, and D++ holds an event's lock while its handlers run, so attaching waits.
	bot.start_timer(detail::one_shot([bot = &bot](dpp::timer handle) { bot->stop_timer(handle); }, attach), 1);
	impl_->engine->start();
}

autoposter::~autoposter() {
	stop();
}

void autoposter::stop() {
	if (impl_->engine) {
		impl_->engine->stop();
	}
}

namespace {

// By value: a callback that destroys the poster must not destroy the engine mid-call.
void post(std::shared_ptr<detail::engine> engine, publisher kind, result_callback done) {
	if (engine) {
		engine->post(kind, std::move(done));
		return;
	}
	if (done) {
		try {
			done({false, 0, "disabled"});
		} catch (...) {
		}
	}
}

}

void autoposter::post_stats(result_callback done) {
	post(impl_->engine, publisher::stats, std::move(done));
}

void autoposter::post_heartbeat(result_callback done) {
	post(impl_->engine, publisher::heartbeat, std::move(done));
}

void autoposter::post_commands(result_callback done) {
	post(impl_->engine, publisher::commands, std::move(done));
}

}
