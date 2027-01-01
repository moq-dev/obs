// SPDX-License-Identifier: GPL-2.0-or-later
//
// Drives moq_source's macOS half on every platform: the scheduling, playout clock and
// rendering that MOQ_OBS_GRAPHICS compiles in. moq-ffi decodes real media over a relay in
// this process, while the renderer (moq-video-mac.mm) is stubbed, so the sanitizers see
// each lock and edge around it. moq-video-mac-test.cpp covers the renderer itself.
//
// Only macOS decodes to a surface. Elsewhere moq-ffi refuses one at setup, so the source
// takes the same CPU fallback it takes on a Mac without VideoToolbox.
#define MOQ_OBS_GRAPHICS
#include "moq-source-harness.h"

// ---------------------------------------------------------------- renderer stubs

namespace {
// Far from the steady clock, so a timestamp on the wrong one is obvious.
constexpr uint64_t WALL_OFFSET = 1'000'000'000'000'000;

uint64_t SteadyNs(Clock::time_point when)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count();
}

// What an upload reports, and a callback that runs while the source lock is free.
std::atomic<const char *> g_upload_error{nullptr};
std::function<void()> g_on_upload;
std::atomic<int> g_uploads{0};
std::atomic<int> g_draws{0};
// What a surface conversion reports (macOS only).
std::atomic<const char *> g_convert_error{nullptr};
} // namespace

extern "C" uint64_t os_gettime_ns()
{
	return SteadyNs(Clock::now()) + WALL_OFFSET;
}

const char *MoQConvertVideo(std::shared_ptr<MoQVideoConverter> &, CVPixelBufferRef input, MoQPicture &out)
{
	if (const char *error = g_convert_error)
		return error;
	out.bgra = std::shared_ptr<std::remove_pointer_t<CVPixelBufferRef>>(input, [](CVPixelBufferRef) {});
	return nullptr;
}

const char *MoQVideoTexture::Upload(const std::shared_ptr<MoQPicture> &next, uint64_t nextGeneration)
{
	g_uploads++;
	// The render thread reads a picture outside the source lock, so read one here too.
	if (next && !next->bgra)
		CHECK(next->rgba.size() == size_t(next->width) * next->height * 4);
	generation = nextGeneration;
	picture = next;
	if (auto callback = std::exchange(g_on_upload, {}))
		callback();
	return next ? g_upload_error.load() : nullptr;
}

void MoQVideoTexture::Draw() const
{
	CHECK(picture);
	g_draws++;
}

MoQVideoTexture::~MoQVideoTexture() {}

namespace {
constexpr uint64_t MS = 1'000'000;
constexpr uint64_t SECOND = 1000 * MS;

// A source playing both kinds, whose media clock the test moves at will.
struct Player {
	TestRelay relay;
	Publisher publisher{relay, "obs/test"};
	moq_source *ctx;
	uint64_t video_us = 0, audio_us = 0;
	size_t pictures = 0;

	explicit Player(bool pause_when_hidden = false)
	{
		reset(relay.Url());
		g_upload_error = nullptr;
		g_convert_error = nullptr;
		obs_data_set_bool(&g_settings, "pause_when_hidden", pause_when_hidden);
		ctx = static_cast<moq_source *>(createSource());
		Join();
	}

	~Player()
	{
		if (ctx)
			destroySource(ctx);
	}

	// Writes both kinds in real time until they play, then waits out every frame written.
	void Join()
	{
		const auto start = Clock::now();
		const uint64_t start_us = std::max({video_us, audio_us, uint64_t{1'000'000}});
		CHECK(WaitFor([&] {
			// Every packet on its 20 ms grid, so the audio has no gaps to wait out.
			const uint64_t elapsed_us = (SteadyNs(Clock::now()) - SteadyNs(start)) / 1000;
			for (uint64_t us = std::max({video_us, audio_us, start_us}) + 20'000;
			     us <= start_us + elapsed_us; us += 20'000) {
				SendVideo(us);
				SendAudio(us);
			}
			std::lock_guard lock(ctx->mutex);
			const auto &conn = ctx->connection;
			return conn && conn->video && conn->audio && ctx->picture;
		}));
		CHECK(WaitFor([&] { return Settled(); }));
		// OBS gets the last audio after the source lock is released.
		Drain(ctx->worker);
	}

	// Whether the source has output the last frame of each kind, holding nothing back.
	bool Settled()
	{
		std::lock_guard lock(ctx->mutex);
		const auto &conn = ctx->connection;
		return Read(conn->video->timeline->video, video_us) && Read(conn->audio->timeline->audio, audio_us) &&
		       !conn->video->waiting;
	}

	static bool Read(const std::optional<uint64_t> &newest, uint64_t us) { return newest && *newest >= us * 1000; }

	void SendVideo(uint64_t us)
	{
		video_us = us;
		TestOk(publisher.video->write_frame(moq::Frame{BLUE[pictures++ % BLUE.size()], Micros(us)}),
		       "write video");
	}

	void SendAudio(uint64_t us)
	{
		audio_us = us;
		TestOk(publisher.audio->write_frame(moq::Frame{{0xfc, 0xff, 0xfe}, Micros(us)}), "write audio");
		TestOk(publisher.audio->cut(), "cut audio");
	}

	// Writes a picture and returns once the source scheduled it.
	void WriteVideo(uint64_t us)
	{
		SendVideo(us);
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			return Read(ctx->connection->video->timeline->video, us);
		}));
	}

	// Writes an audio frame and returns the wall clock OBS was handed for it.
	uint64_t WriteAudio(uint64_t us)
	{
		const int before = g_output_audio;
		SendAudio(us);
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			return Read(ctx->connection->audio->timeline->audio, us) && g_output_audio > before;
		}));
		return lastAudio().timestamp;
	}

	// Lets `elapsed` pass on the playout clock without waiting it out. Audio that kept
	// playing meanwhile is that much further along, leaving only the video behind.
	void Elapse(std::chrono::nanoseconds elapsed, bool audio_played)
	{
		std::lock_guard lock(ctx->mutex);
		ctx->playout.anchor->when -= elapsed;
		ctx->playout.anchor->wall -= elapsed.count();
		if (audio_played) {
			auto &timeline = ctx->connection->audio->timeline;
			timeline = std::make_shared<Timeline>(*timeline);
			timeline->base += elapsed.count();
		}
	}

	std::shared_ptr<MoQPicture> Picture()
	{
		std::lock_guard lock(ctx->mutex);
		return ctx->picture;
	}

	std::shared_ptr<MoQPicture> Waiting()
	{
		std::lock_guard lock(ctx->mutex);
		const auto &conn = ctx->connection;
		return conn && conn->video ? conn->video->waiting : nullptr;
	}

	MoQPlayout Playout()
	{
		std::lock_guard lock(ctx->mutex);
		return ctx->playout;
	}

	void Render() { g_info.video_render(ctx, nullptr); }
	std::string Status()
	{
		obs_properties_destroy(g_info.get_properties(ctx));
		return g_status;
	}
};

bool SameAnchor(const MoQPlayout &a, const MoQPlayout &b)
{
	return a.anchor && b.anchor && a.anchor->pts == b.anchor->pts && a.anchor->when == b.anchor->when &&
	       a.anchor->wall == b.anchor->wall;
}

bool Near(uint64_t a, uint64_t b)
{
	return (a > b ? a - b : b - a) <= MS;
}

// ------------------------------------------------------------------------ clock

void TestPlayout()
{
	using std::chrono::nanoseconds;
	const auto start = Clock::now();
	const auto at = [&](uint64_t ns) {
		return start + nanoseconds(ns);
	};
	const nanoseconds zero{0};
	constexpr uint64_t WALL = 1'000 * SECOND;

	// Whichever kind comes first, the other lands on its clock.
	{
		MoQPlayout playout;
		playout.anchor_at(10 * SECOND, start, WALL);
		CHECK(playout.schedule_video(10 * SECOND, start, WALL, false) == zero);
		CHECK(playout.wall_pts(10 * SECOND + 500 * MS) == WALL + 500 * MS);
		CHECK(playout.wall_pts(10 * SECOND - 500 * MS) == WALL - 500 * MS);
		CHECK(playout.schedule_video(10 * SECOND + 500 * MS, at(200 * MS), WALL + 200 * MS, true) ==
		      nanoseconds(300 * MS));
		CHECK(playout.wall_pts(0) == WALL - 10 * SECOND);
		CHECK(playout.wall_pts(UINT64_MAX) == UINT64_MAX);
	}
	report("the kind that joins second shares the first one's clock");

	// The bound is strict, as libobs's is.
	{
		MoQPlayout playout;
		playout.anchor_at(0, start, WALL);
		CHECK(playout.schedule_video(2 * SECOND, start, WALL, true) == nanoseconds(2 * SECOND));
		CHECK(!playout.video);
		CHECK(playout.schedule_video(2 * SECOND + 1, start, WALL, true) == zero);
		CHECK(playout.video.has_value());
	}
	report("a picture waits up to the OBS timestamp variance");

	// A stall: late pictures show at once until they catch up, and audio never moves.
	{
		MoQPlayout playout;
		playout.anchor_at(0, start, WALL);
		for (uint64_t pts = SECOND; pts < 10 * SECOND; pts += SECOND)
			CHECK(playout.schedule_video(pts, at(10 * SECOND), WALL + 10 * SECOND, true) == zero);
		CHECK(playout.schedule_video(11 * SECOND, at(10 * SECOND), WALL + 10 * SECOND, true) ==
		      nanoseconds(SECOND));
		CHECK(!playout.video && playout.wall_pts(11 * SECOND) == WALL + 11 * SECOND);
	}
	report("late pictures catch up with the audio");

	// A jump: pictures pace themselves from the first one out of bounds, then rejoin.
	{
		MoQPlayout playout;
		playout.anchor_at(0, start, WALL);
		CHECK(playout.schedule_video(60 * SECOND, at(SECOND), WALL + SECOND, true) == zero);
		CHECK(playout.schedule_video(61 * SECOND, at(SECOND), WALL + SECOND, true) == nanoseconds(SECOND));
		CHECK(playout.wall_pts(SECOND) == WALL + SECOND);
		CHECK(playout.schedule_video(61 * SECOND, at(60 * SECOND), WALL + 60 * SECOND, true) ==
		      nanoseconds(SECOND));
		CHECK(!playout.video && playout.wall_pts(61 * SECOND) == WALL + 61 * SECOND);
	}
	report("early pictures pace themselves until the audio reaches them");

	// Without audio both kinds follow the picture, so audio that joins lines up with it.
	{
		MoQPlayout playout;
		playout.anchor_at(0, start, WALL);
		CHECK(playout.schedule_video(SECOND, at(10 * SECOND), WALL + 10 * SECOND, false) == zero);
		CHECK(playout.wall_pts(SECOND) == WALL + 10 * SECOND);
		CHECK(playout.schedule_video(30 * SECOND, at(10 * SECOND), WALL + 10 * SECOND, true) == zero);
		CHECK(playout.wall_pts(SECOND) == WALL + 10 * SECOND);
		// The audio left, so the clock the pictures were on is now the only one.
		CHECK(playout.schedule_video(31 * SECOND, at(10 * SECOND), WALL + 10 * SECOND, false) ==
		      nanoseconds(SECOND));
		CHECK(!playout.video && playout.wall_pts(30 * SECOND) == WALL + 10 * SECOND);
	}
	report("audio joining after a stall lines up with the picture");

	{
		MoQPlayout playout;
		playout.anchor_at(0, start, WALL);
		playout.schedule_video(30 * SECOND, start, WALL, true);
		playout.blank_video(true);
		CHECK(playout.anchor && !playout.video);
		playout.blank_video(false);
		CHECK(!playout.anchor);
	}
	report("blanking keeps the clock only while audio plays");

	{
		MoQPlayout playout;
		playout.anchor_at(10 * SECOND, start, WALL);
		CHECK(!playout.audio_adrift(10 * SECOND, at(2 * SECOND)));
		CHECK(playout.audio_adrift(10 * SECOND, at(2 * SECOND + 1)));
		CHECK(!playout.audio_adrift(12 * SECOND, start));
		CHECK(playout.audio_adrift(12 * SECOND + 1, start));
	}
	report("audio drifts past the OBS timestamp variance");

	// Any run of picture timestamps, with audio playing: the audio clock never moves, and
	// no picture waits past the bound.
	std::mt19937_64 rng(271);
	for (int run = 0; run < 200; run++) {
		MoQPlayout playout;
		const uint64_t origin = rng() % (100 * SECOND);
		playout.anchor_at(origin, start, WALL);
		uint64_t now = 0;
		for (int step = 0; step < 100; step++) {
			now += rng() % (run % 2 ? 50 * MS : 5 * SECOND);
			const uint64_t pts = step % 10 ? origin + now + rng() % SECOND : rng();
			const auto hold = playout.schedule_video(pts, at(now), WALL + now, true);
			CHECK(hold >= zero && hold <= nanoseconds(kObsTimestampVariance));
			CHECK(playout.wall_pts(origin + now) == WALL + now);
			// Any picture within reach of the audio keeps exact sync with it.
			if (pts >= origin + now && pts - origin - now <= kObsTimestampVariance)
				CHECK(hold == nanoseconds(pts - origin - now));
		}
	}
	report("no picture timestamp moves the audio clock");
}

// --------------------------------------------------------------- A/V over a relay

void TestSync()
{
	// The next picture is ten seconds late, between two audio frames.
	{
		Player player;
		const uint64_t last = player.video_us;
		player.Elapse(std::chrono::seconds(10), true);
		const auto before = player.Playout();
		const uint64_t first = player.WriteAudio(last + 20'000);
		const auto picture = player.Picture();
		player.WriteVideo(last + 20'000);
		CHECK(!player.Waiting() && player.Picture() != picture);
		CHECK(SameAnchor(before, player.Playout()));
		CHECK(Near(player.WriteAudio(last + 40'000), first + 20 * MS));
		// The timestamp is on the OBS clock, near now.
		CHECK(first > WALL_OFFSET);
		CHECK(!g_audio_rewound);
	}
	report("a video stall leaves continuous audio alone");

	// The publisher pauses, then both kinds go on where they left off. Left ten seconds in
	// the past, OBS would drop the audio for good.
	{
		Player player;
		const uint64_t last = player.video_us;
		player.Elapse(std::chrono::seconds(10), false);
		const auto before = player.Playout();
		const uint64_t start = os_gettime_ns();
		const uint64_t first = player.WriteAudio(last + 20'000);
		CHECK(first >= start && first <= os_gettime_ns());
		const auto after = player.Playout();
		CHECK(!SameAnchor(before, after));
		player.WriteVideo(last + 20'000);
		CHECK(Near(player.WriteAudio(last + 40'000), first + 20 * MS));
		CHECK(SameAnchor(after, player.Playout()) && !player.Playout().video);
	}
	report("a stall of both kinds resumes on the OBS clock");

	{
		Player player;
		const uint64_t last = player.video_us;
		const auto before = player.Playout();
		const uint64_t first = player.WriteAudio(last + 20'000);
		const auto picture = player.Picture();
		player.WriteVideo(last + 30'000'000);
		CHECK(!player.Waiting() && player.Picture() != picture);
		const auto after = player.Playout();
		CHECK(SameAnchor(before, after) && after.video);
		CHECK(Near(player.WriteAudio(last + 40'000), first + 20 * MS));
		CHECK(!g_audio_rewound);
	}
	report("a video jump leaves continuous audio alone");

	// The catalog drops its video, then brings it back.
	{
		Player player;
		const auto catalog = CatalogSnapshot(player.publisher);
		const auto before = player.Playout();
		const uint64_t last = player.audio_us;
		const uint64_t first = player.WriteAudio(last + 20'000);
		auto silent = catalog;
		silent.video.clear();
		uint64_t generation;
		{
			std::lock_guard lock(player.ctx->mutex);
			generation = player.ctx->picture_generation;
			moq_source_subscribe_video(player.ctx, player.ctx->connection, silent);
			CHECK(player.ctx->picture_generation > generation);
			CHECK(!player.ctx->picture && !player.ctx->connection->video);
		}
		CHECK(SameAnchor(before, player.Playout()));
		CHECK(Near(player.WriteAudio(last + 40'000), first + 20 * MS));
		DeliverCatalog(player.ctx, catalog);
		player.Join();
		CHECK(SameAnchor(before, player.Playout()));
		const uint64_t next = player.audio_us + 20'000;
		CHECK(Near(player.WriteAudio(next), first + (next - last - 20'000) * 1000));
	}
	report("blanking video leaves continuous audio alone");

	// A publisher restarting its clock is a new timeline, which does move the shared clock.
	{
		Player player;
		player.WriteVideo(player.video_us + 30'000'000);
		const auto before = player.Playout();
		CHECK(before.video);
		{
			std::lock_guard lock(player.ctx->mutex);
			moq_source_pts(player.ctx, *player.ctx->connection->video->timeline, 0);
		}
		const auto after = player.Playout();
		CHECK(!SameAnchor(before, after) && !after.video);
	}
	report("a timeline restart moves the shared clock");
}

// -------------------------------------------------------------------- scheduling

void TestScheduling()
{
	// A picture ahead of its time waits, and stops the source reading another.
	{
		Player player;
		const auto shown = player.Picture();
		player.WriteVideo(player.video_us + 1'900'000);
		const auto next = player.Waiting();
		CHECK(next && player.Picture() == shown);
		{
			// Let its time come.
			std::lock_guard lock(player.ctx->mutex);
			player.ctx->connection->video->due = Clock::now();
			moq_source_arm(player.ctx);
		}
		CHECK(WaitFor([&] { return player.Picture() == next; }));
		CHECK(!player.Waiting());
		// It reads on after the wait.
		player.WriteVideo(player.video_us + 20'000);
	}
	report("a future picture shows when it is due");

	// Hiding, reconnecting, or destroying drops a picture still waiting.
	for (const char *how : {"hide", "reconnect", "destroy"}) {
		Player player(true);
		player.Render();
		player.WriteVideo(player.video_us + 1'900'000);
		std::weak_ptr<MoQPicture> waiting = player.Waiting();
		CHECK(!waiting.expired());
		if (strcmp(how, "destroy") == 0) {
			destroySource(std::exchange(player.ctx, nullptr));
			CHECK(waiting.expired());
			continue;
		}
		if (strcmp(how, "reconnect") == 0) {
			// The relay may replay a picture as soon as the lock is free.
			std::lock_guard lock(player.ctx->mutex);
			const uint64_t before = player.ctx->picture_generation;
			moq_source_reconnect(player.ctx);
			CHECK(waiting.expired());
			CHECK(!player.ctx->picture && player.ctx->picture_generation > before);
		} else {
			g_info.hide(player.ctx);
			CHECK(waiting.expired());
			CHECK(!player.Picture() && !player.Playout().anchor);
			CHECK(g_info.get_width(player.ctx) == 0 && g_info.get_height(player.ctx) == 0);
			const int draws = g_draws;
			player.Render();
			CHECK(g_draws == draws);
			CHECK(player.Status().find("Status: Paused (hidden)") == 0);
			g_info.show(player.ctx);
		}
		const int draws = g_draws;
		player.Join();
		player.Render();
		CHECK(g_draws == draws + 1);
	}
	report("hiding, reconnecting and destroying drop a waiting picture");
}

// --------------------------------------------------------------------- rendering

void TestRender()
{
	{
		Player player;
		const auto picture = player.Picture();
		CHECK(g_info.get_width(player.ctx) == 64 && g_info.get_height(player.ctx) == 64);
		const int draws = g_draws;
		player.Render();
		CHECK(g_draws == draws + 1);

		// The source blanks while the picture uploads, then shows another.
		g_on_upload = [&] {
			std::lock_guard lock(player.ctx->mutex);
			moq_source_blank_video(player.ctx);
		};
		player.Render();
		CHECK(!g_on_upload && g_draws == draws + 1);
		{
			std::lock_guard lock(player.ctx->mutex);
			player.ctx->picture = picture;
		}
		g_on_upload = [&] {
			std::lock_guard lock(player.ctx->mutex);
			moq_source_blank_video(player.ctx);
			player.ctx->picture = std::make_shared<MoQPicture>(*picture);
		};
		player.Render();
		CHECK(!g_on_upload && g_draws == draws + 1);
		player.Render();
		CHECK(g_draws == draws + 2);
	}
	report("an upload that a blank overtakes is never drawn");

	// A failed import names the track whose picture it was, even once another one plays.
	{
		Player player;
		std::shared_ptr<Track> track, replacement = std::make_shared<Track>("Video", "other");
		{
			std::lock_guard lock(player.ctx->mutex);
			track = player.ctx->connection->video;
			CHECK(player.ctx->picture_track.lock() == track);
		}
		Drain(player.ctx->worker);
		const int refreshes = g_refreshes;
		g_upload_error = "stub import failed";
		g_on_upload = [&] {
			std::lock_guard lock(player.ctx->mutex);
			player.ctx->picture_track = replacement;
		};
		player.Render();
		{
			std::lock_guard lock(player.ctx->mutex);
			CHECK(track->fallback == "stub import failed" && replacement->fallback.empty());
			player.ctx->picture_track = track;
		}
		// The same failure again is not news.
		player.Render();
		Drain(player.ctx->worker);
		CHECK(g_refreshes == refreshes + 1);
		CHECK(player.Status().find("CPU · stub import failed") != std::string::npos);
		track.reset();

		// Later pictures take the CPU path and carry their own pixels.
		g_upload_error = nullptr;
		player.WriteVideo(player.video_us + 20'000);
		CHECK(WaitFor([&] { return player.Settled(); }));
		CHECK(player.Picture()->rgba.size() == 64 * 64 * 4 && !player.Picture()->bgra);
		player.Render();
	}
	report("a failed import falls back for the track that drew it");

	{
#ifdef __APPLE__
		const std::string expected = "stub conversion failed";
#else
		const std::string expected = "No VideoToolbox pixel buffer";
#endif
		Player player;
		{
			std::lock_guard lock(player.ctx->mutex);
			const auto &track = player.ctx->connection->video;
#ifdef __APPLE__
			CHECK(track->native_surface && track->fallback.empty() && player.ctx->picture->bgra);
#else
			CHECK(!track->native_surface && track->fallback.find("VideoToolbox setup failed") == 0);
			// Pretend setup worked, so the missing surface shows up on a picture instead.
			track->native_surface = true;
			track->fallback.clear();
#endif
		}
		g_convert_error = "stub conversion failed";
		Drain(player.ctx->worker);
		const int refreshes = g_refreshes;
		player.WriteVideo(player.video_us + 20'000);
		CHECK(WaitFor([&] { return player.Settled(); }));
		Drain(player.ctx->worker);
		CHECK(g_refreshes == refreshes + 1);
		{
			std::lock_guard lock(player.ctx->mutex);
			CHECK(player.ctx->connection->video->fallback == expected);
		}
		CHECK(player.Status().find("CPU · " + expected) != std::string::npos);
		CHECK(!player.Picture()->bgra && player.Picture()->rgba.size() == 64 * 64 * 4);
	}
	report("a picture without a surface falls back to the CPU");

	// The compositor never stops while the source is hidden and shown under it.
	{
		Player player(true);
		std::atomic<bool> rendering{true};
		std::thread compositor([&] {
			while (rendering) {
				player.Render();
				g_info.get_width(player.ctx);
				g_info.get_height(player.ctx);
			}
		});
		for (int round = 0; round < 5; round++) {
			g_info.hide(player.ctx);
			g_info.show(player.ctx);
			player.Join();
		}
		rendering = false;
		compositor.join();
	}
	report("rendering races hiding and showing");
}
} // namespace

int main(int argc, char **argv)
{
	return RunSourceTests(argc, argv,
			      {
				      {"playout", TestPlayout},
				      {"sync", TestSync},
				      {"scheduling", TestScheduling},
				      {"render", TestRender},
			      });
}
