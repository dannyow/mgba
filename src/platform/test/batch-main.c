/* Copyright (c) 2013-2025 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* mgba-batch: headless one-shot scenario runner for automated testing.
 *
 * Runs a ROM without video or audio output for a bounded number of frames,
 * optionally driving it from a Lua script. The script sees the same `emu`,
 * `console` and `callbacks` API as the GUI scripting console; the "frame"
 * callback fires deterministically after every emulated frame.
 *
 * Exit protocol:
 *   - the script sets the global BATCH_EXIT to a number to stop the run and
 *     use it as the process exit code (0 = pass);
 *   - if a script was given and never sets BATCH_EXIT within the frame
 *     budget, the exit code is 124 (timeout, mirroring coreutils);
 *   - with no script the run exits 0 after the frame budget (boot smoke);
 *   - infrastructure errors (bad ROM, script load failure) exit 125.
 *
 * The script also receives BATCH_FRAMES (the frame budget) and, when -A is
 * given, BATCH_ARTIFACTS (a directory for screenshots and other outputs);
 * a run.json summary is written there at the end of the run.
 */

#include <mgba/core/config.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/core/scripting.h>
#ifdef M_CORE_GBA
#include <mgba/internal/gba/gba.h>
#endif
#include <mgba/script/context.h>
#include <mgba/script/types.h>
#include <mgba/internal/script/lua.h>

#include <mgba/feature/commandline.h>
#include <mgba-util/vfs.h>

#include <errno.h>
#include <signal.h>
#include <sys/stat.h>

#define BATCH_OPTIONS "F:L:A:"
#define BATCH_USAGE \
	"Additional options:\n" \
	"  -F FRAMES        Frame budget (default: 3600)\n" \
	"  -L FILE          Lua scenario script to load before running\n" \
	"  -A DIR           Artifacts directory (run.json, script outputs)\n" \

struct BatchOpts {
	int frames;
	char* script;
	char* artifacts;
};

static bool _parseBatchOpts(struct mSubParser* parser, int option, const char* arg);
static void _batchShutdown(int signal);

static bool _dispatchExiting = false;
static color_t _videoBuffer[256 * 256];

int main(int argc, char* argv[]) {
	signal(SIGINT, _batchShutdown);
	setvbuf(stdout, NULL, _IOLBF, 0);

	struct BatchOpts batchOpts = { 3600, NULL, NULL };
	struct mSubParser subparser = {
		.usage = BATCH_USAGE,
		.parse = _parseBatchOpts,
		.extraOptions = BATCH_OPTIONS,
		.opts = &batchOpts
	};

	struct mArguments args;
	bool parsed = mArgumentsParse(&args, argc, argv, &subparser, 1);
	if (!args.fname) {
		parsed = false;
	}
	if (!parsed || args.showHelp) {
		usage(argv[0], NULL, NULL, &subparser, 1);
		return !parsed ? 125 : 0;
	}
	if (args.showVersion) {
		version(argv[0]);
		return 0;
	}

	int exitCode = 125;
	bool sawExit = false;
	int framesRun = 0;

	struct mCore* core = mCoreFind(args.fname);
	if (!core) {
		mArgumentsDeinit(&args);
		return 125;
	}
	core->init(core);
	core->setVideoBuffer(core, _videoBuffer, 256);
	// mCoreConfigInit without mCoreConfigLoad: batch runs must not inherit
	// the user's config file, or runs stop being reproducible across machines
	mCoreConfigInit(&core->config, "batch");
	mArgumentsApply(&args, NULL, 0, &core->config);
	mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "remove");
	mCoreConfigSetDefaultIntValue(&core->config, "logToStdout", true);
	// Quiet by default: keep script/game-facing output, drop DEBUG/STUB noise
	mCoreConfigSetDefaultIntValue(&core->config, "logLevel",
	                              mLOG_FATAL | mLOG_ERROR | mLOG_WARN | mLOG_GAME_ERROR | mLOG_INFO);

	// Static like rom-test's: mStandardLoggerInit does not initialize the
	// logFile/logToStdout fields, so stack garbage there calls through a
	// junk VFile pointer the first time a log line passes the filter
	static struct mStandardLogger logger;
	mStandardLoggerInit(&logger);
	mStandardLoggerConfig(&logger, &core->config);
	mLogSetDefaultLogger(&logger.d);

	struct mScriptContext context;
	mScriptContextInit(&context);
	struct mScriptEngineContext* lua = mScriptContextRegisterEngine(&context, mSCRIPT_ENGINE_LUA);
	mScriptContextAttachStdlib(&context);
	mScriptContextAttachSocket(&context);
	mScriptContextAttachLogger(&context, &logger.d);

	if (!mCoreLoadFile(core, args.fname)) {
		goto cleanup;
	}
	core->reset(core);

	mScriptContextAttachCore(&context, core);

	if (batchOpts.artifacts) {
		mkdir(batchOpts.artifacts, 0755); // best effort; may already exist
		struct mScriptValue* dir = mScriptStringCreateFromUTF8(batchOpts.artifacts);
		mScriptContextSetGlobal(&context, "BATCH_ARTIFACTS", dir);
	}
	struct mScriptValue* budget = mScriptValueAlloc(mSCRIPT_TYPE_MS_S32);
	budget->value.s32 = batchOpts.frames;
	mScriptContextSetGlobal(&context, "BATCH_FRAMES", budget);

	if (batchOpts.script) {
		// load() only compiles the chunk; run() executes the top level,
		// which is where scenarios register their callbacks
		if (!mScriptContextLoadFile(&context, batchOpts.script) || !lua->run(lua)) {
			fprintf(stderr, "failed to load script: %s\n", batchOpts.script);
			goto cleanup;
		}
	}

	mScriptContextTriggerCallback(&context, "start");
	mScriptContextTriggerCallback(&context, "reset");

#ifdef M_CORE_GBA
	struct GBA* gba = core->platform(core) == mPLATFORM_GBA ? core->board : NULL;
#endif


	while (framesRun < batchOpts.frames && !_dispatchExiting) {
		core->runFrame(core);
		++framesRun;
#ifdef M_CORE_GBA
		// Guest assert (debug port write): hard stop before any callbacks
		if (gba && gba->debugAsserted) {
			printf("BATCH_ASSERT code=%u frame=%d cycle=%llu\n",
			       gba->debugAssertCode, framesRun,
			       (unsigned long long) gba->debugAssertCycles);
			exitCode = 2;
			sawExit = true;
			break;
		}
#endif
		mScriptContextTriggerCallback(&context, "frame");

		struct mScriptValue* exitVal = lua->getGlobal(lua, "BATCH_EXIT");
		if (exitVal) {
			if (exitVal->type == mSCRIPT_TYPE_MS_S64) {
				exitCode = exitVal->value.s64;
				sawExit = true;
			} else if (exitVal->type == mSCRIPT_TYPE_MS_S32) {
				exitCode = exitVal->value.s32;
				sawExit = true;
			} else if (exitVal->type == mSCRIPT_TYPE_MS_F64) {
				exitCode = (int) exitVal->value.f64;
				sawExit = true;
			}
			mScriptValueDeref(exitVal);
			if (sawExit) {
				break;
			}
		}
	}

	if (!sawExit) {
		// Budget exhausted: pass for a plain boot smoke, timeout under a script
		exitCode = batchOpts.script ? 124 : 0;
	}
	if (exitCode < 0 || exitCode > 125) {
		exitCode = 125;
	}

	mScriptContextTriggerCallback(&context, "shutdown");
	printf("BATCH_RESULT frames=%d/%d exit=%d\n", framesRun, batchOpts.frames, exitCode);

	if (batchOpts.artifacts) {
		char path[PATH_MAX];
		snprintf(path, sizeof(path), "%s/run.json", batchOpts.artifacts);
		FILE* manifest = fopen(path, "w");
		if (manifest) {
			fprintf(manifest,
			        "{\n"
			        "  \"rom\": \"%s\",\n"
			        "  \"script\": \"%s\",\n"
			        "  \"frames_requested\": %d,\n"
			        "  \"frames_run\": %d,\n"
			        "  \"exit_code\": %d\n"
			        "}\n",
			        args.fname, batchOpts.script ? batchOpts.script : "",
			        batchOpts.frames, framesRun, exitCode);
			fclose(manifest);
		}
	}

	core->unloadROM(core);

cleanup:
	mScriptContextDetachCore(&context);
	mScriptContextDeinit(&context);
	mArgumentsDeinit(&args);
	mStandardLoggerDeinit(&logger);
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	free(batchOpts.script);
	free(batchOpts.artifacts);

	return exitCode;
}

static void _batchShutdown(int signal) {
	UNUSED(signal);
	_dispatchExiting = true;
}

static bool _parseBatchOpts(struct mSubParser* parser, int option, const char* arg) {
	struct BatchOpts* opts = parser->opts;
	errno = 0;
	switch (option) {
	case 'F': {
		char* parseEnd;
		long frames = strtol(arg, &parseEnd, 0);
		if (errno || frames <= 0 || frames > INT_MAX || *parseEnd) {
			return false;
		}
		opts->frames = frames;
		return true;
	}
	case 'L':
		opts->script = strdup(arg);
		return true;
	case 'A':
		opts->artifacts = strdup(arg);
		return true;
	default:
		return false;
	}
}
