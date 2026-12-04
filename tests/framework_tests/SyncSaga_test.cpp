// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Poco/Exception.h"
#include "Poco/Logger.h"
#include "Poco/NullChannel.h"

#include "framework/SyncSaga.h"

namespace {
	void Check(bool condition, const std::string &message) {
		if (!condition) {
			std::cerr << "TEST FAILURE: " << message << '\n';
			std::exit(EXIT_FAILURE);
		}
	}
} // namespace

int main() {
	using namespace OpenWifi;

	Poco::Logger::root().setChannel(new Poco::NullChannel);
	auto &logger = Poco::Logger::get("sync-saga-test");

	// 1. Happy path runs forward steps in order and runs no compensations
	{
		std::vector<std::string> trace;
		SyncSaga saga(logger, "TEST_HAPPY");
		saga.AddStep(
			"s1",
			[&]() {
				trace.push_back("f1");
				return true;
			},
			[&]() {
				trace.push_back("c1");
				return true;
			});
		saga.AddStep(
			"s2",
			[&]() {
				trace.push_back("f2");
				return true;
			},
			[&]() {
				trace.push_back("c2");
				return true;
			});
		saga.AddStep("s3", [&]() {
			trace.push_back("f3");
			return true;
		});

		Check(saga.Execute(), "happy path Execute returns true");
		Check(saga.FailedStep().empty(), "happy path has no failed step");
		Check(trace == std::vector<std::string>({"f1", "f2", "f3"}),
			  "happy path runs f1->f2->f3 only");
	}

	// 2. Partial failure at step 2 compensates only step 1 and skips step 3
	{
		std::vector<std::string> trace;
		SyncSaga saga(logger, "TEST_PARTIAL");
		saga.AddStep(
			"s1",
			[&]() {
				trace.push_back("f1");
				return true;
			},
			[&]() {
				trace.push_back("c1");
				return true;
			});
		saga.AddStep(
			"s2",
			[&]() {
				trace.push_back("f2-fail");
				return false;
			},
			[&]() {
				trace.push_back("c2-should-not-run");
				return true;
			});
		saga.AddStep(
			"s3",
			[&]() {
				trace.push_back("f3-should-not-run");
				return true;
			},
			[&]() {
				trace.push_back("c3-should-not-run");
				return true;
			});

		Check(!saga.Execute(), "step 2 failure Execute returns false");
		Check(saga.FailedStep() == "s2", "FailedStep records s2");
		Check(saga.LastCompensationClean(), "c1 succeeded cleanly");
		Check(trace == std::vector<std::string>({"f1", "f2-fail", "c1"}),
			  "partial failure runs f1 -> f2-fail -> c1");
	}

	// 3. Pivot step failure triggers full LIFO compensation
	{
		std::vector<std::string> trace;
		SyncSaga saga(logger, "TEST_PIVOT");
		saga.AddStep(
			"s1",
			[&]() {
				trace.push_back("f1");
				return true;
			},
			[&]() {
				trace.push_back("c1");
				return true;
			});
		saga.AddStep(
			"s2",
			[&]() {
				trace.push_back("f2");
				return true;
			},
			[&]() {
				trace.push_back("c2");
				return true;
			});
		saga.AddStep("pivot", [&]() {
			trace.push_back("f3-pivot-fail");
			return false;
		});

		Check(!saga.Execute(), "pivot failure returns false");
		Check(saga.FailedStep() == "pivot", "FailedStep records pivot");
		Check(trace == std::vector<std::string>({"f1", "f2", "f3-pivot-fail", "c2", "c1"}),
			  "pivot failure compensates in LIFO order c2 -> c1");
	}

	// 4. Exceptions in forward steps trigger clean LIFO compensation
	{
		std::vector<std::string> trace;
		SyncSaga saga(logger, "TEST_EXCEPTIONS");
		saga.AddStep(
			"s1",
			[&]() {
				trace.push_back("f1");
				return true;
			},
			[&]() {
				trace.push_back("c1");
				return true;
			});
		saga.AddStep("s2", [&]() -> bool { throw Poco::RuntimeException("boom"); });

		Check(!saga.Execute(), "thrown exception fails saga cleanly");
		Check(saga.FailedStep() == "s2", "FailedStep records throwing step");
		Check(trace == std::vector<std::string>({"f1", "c1"}),
			  "exception runs compensation for completed steps");
	}

	// 5. Best-effort continuation when earlier compensation throws or returns false
	{
		std::vector<std::string> trace;
		SyncSaga saga(logger, "TEST_BEST_EFFORT");
		saga.AddStep(
			"s1",
			[&]() {
				trace.push_back("f1");
				return true;
			},
			[&]() {
				trace.push_back("c1");
				return true;
			});
		saga.AddStep(
			"s2",
			[&]() {
				trace.push_back("f2");
				return true;
			},
			[&]() -> bool {
				trace.push_back("c2-fail");
				return false;
			});
		saga.AddStep(
			"s3",
			[&]() {
				trace.push_back("f3");
				return true;
			},
			[&]() -> bool {
				trace.push_back("c3-throw");
				throw std::runtime_error("undo-error");
			});
		saga.AddStep("s4", [&]() { return false; });

		Check(!saga.Execute(), "step 4 failure returns false");
		Check(!saga.LastCompensationClean(),
			  "LastCompensationClean is false when any undo fails or throws");
		Check(saga.PendingCompensationCount() == 0,
			  "pending compensations cleared after CompensateAll");
		Check(trace ==
				  std::vector<std::string>({"f1", "f2", "f3", "c3-throw", "c2-fail", "c1"}),
			  "all compensations attempted in LIFO order despite throw/false");
		Check(saga.CompensateAll(), "second CompensateAll call is a clean no-op");
		Check(trace.size() == 6, "second CompensateAll does not duplicate undo actions");
	}

	std::cout << "All SyncSaga unit tests passed.\n";
	return 0;
}
