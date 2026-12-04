// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial

#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "Poco/Exception.h"
#include "Poco/Logger.h"
#include "fmt/format.h"

namespace OpenWifi {

	/**
	 * Lightweight synchronous orchestrated Saga runner for multi-step workflows.
	 *
	 * Executes forward actions in registration order, records each succeeded step's
	 * compensation callback, and on failure executes recorded compensations in reverse
	 * (LIFO) order on a best-effort basis without aborting early if an undo fails.
	 */
	class SyncSaga {
	  public:
		using ForwardFn = std::function<bool()>;
		using CompensateFn = std::function<bool()>;

		struct StepEntry {
			std::string name;
			ForwardFn forward;
			CompensateFn compensate;
		};

		explicit SyncSaga(Poco::Logger &logger, std::string workflowName = "SAGA")
			: logger_(logger), workflowName_(std::move(workflowName)) {}

		SyncSaga(const SyncSaga &) = delete;
		SyncSaga &operator=(const SyncSaga &) = delete;

		void AddStep(std::string name, ForwardFn forward, CompensateFn compensate = nullptr) {
			steps_.push_back(
				StepEntry{std::move(name), std::move(forward), std::move(compensate)});
		}

		bool Step(std::string name, const ForwardFn &forward, CompensateFn compensate = nullptr) {
			if (!forward) {
				failedStep_ = std::move(name);
				return false;
			}
			bool ok = false;
			try {
				ok = forward();
			} catch (const Poco::Exception &e) {
				poco_error(logger_, fmt::format("[{}]: Step [{}] threw Poco exception: {}",
												workflowName_, name, e.displayText()));
				ok = false;
			} catch (const std::exception &e) {
				poco_error(logger_, fmt::format("[{}]: Step [{}] threw exception: {}",
												workflowName_, name, e.what()));
				ok = false;
			} catch (...) {
				poco_error(logger_,
						   fmt::format("[{}]: Step [{}] threw unknown exception.", workflowName_,
									   name));
				ok = false;
			}

			if (ok) {
				if (compensate) {
					completedCompensations_.push_back(
						CompletedCompensation{std::move(name), std::move(compensate)});
				}
				return true;
			}

			failedStep_ = std::move(name);
			return false;
		}

		bool Execute() {
			for (const auto &entry : steps_) {
				if (!Step(entry.name, entry.forward, entry.compensate)) {
					CompensateAll();
					return false;
				}
			}
			return true;
		}

		bool CompensateAll() {
			if (completedCompensations_.empty()) {
				return true;
			}
			bool allSucceeded = true;
			for (auto it = completedCompensations_.rbegin(); it != completedCompensations_.rend();
				 ++it) {
				bool ok = false;
				try {
					ok = it->compensate();
				} catch (const Poco::Exception &e) {
					poco_warning(logger_,
								 fmt::format("[{}]: Compensation for [{}] threw Poco exception: {}",
											 workflowName_, it->name, e.displayText()));
					ok = false;
				} catch (const std::exception &e) {
					poco_warning(logger_,
								 fmt::format("[{}]: Compensation for [{}] threw exception: {}",
											 workflowName_, it->name, e.what()));
					ok = false;
				} catch (...) {
					poco_warning(logger_,
								 fmt::format("[{}]: Compensation for [{}] threw unknown exception.",
											 workflowName_, it->name));
					ok = false;
				}
				if (!ok) {
					poco_warning(logger_, fmt::format("[{}]: Compensation for step [{}] failed.",
													  workflowName_, it->name));
					allSucceeded = false;
				}
			}
			completedCompensations_.clear();
			lastCompensationClean_ = allSucceeded;
			return allSucceeded;
		}

		[[nodiscard]] const std::string &FailedStep() const { return failedStep_; }
		[[nodiscard]] bool LastCompensationClean() const { return lastCompensationClean_; }
		[[nodiscard]] std::size_t PendingCompensationCount() const {
			return completedCompensations_.size();
		}

	  private:
		struct CompletedCompensation {
			std::string name;
			CompensateFn compensate;
		};

		Poco::Logger &logger_;
		std::string workflowName_;
		std::vector<StepEntry> steps_;
		std::vector<CompletedCompensation> completedCompensations_;
		std::string failedStep_;
		bool lastCompensationClean_ = true;
	};

} // namespace OpenWifi
