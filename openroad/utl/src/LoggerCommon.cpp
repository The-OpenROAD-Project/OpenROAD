// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "LoggerCommon.h"

#include <cstdint>
#include <string>

#include "utl/Logger.h"

#ifndef BAZEL
namespace ord {
// Defined in OpenRoad.i
utl::Logger* getLogger();
}  // namespace ord
#endif

namespace utl {

#ifdef BAZEL
static Logger* getLogger()
{
  return Logger::defaultLogger();
}
#else
using ord::getLogger;
#endif

void report(const char* msg)
{
  Logger* logger = getLogger();
  logger->report(msg);
}

void info(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->info(tool, id, "{}", msg);
}

void warn(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->warn(tool, id, "{}", msg);
}

void error(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->error(tool, id, "{}", msg);
}

void critical(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->critical(tool, id, "{}", msg);
}

void open_metrics(const char* metrics_filename)
{
  Logger* logger = getLogger();
  logger->getMetrics()->addSink(metrics_filename);
}

void close_metrics(const char* metrics_filename)
{
  Logger* logger = getLogger();
  logger->getMetrics()->removeSink(metrics_filename);
}

void metric(const char* metric, const char* value)
{
  Logger* logger = getLogger();
  logger->metric(metric, value);
}

void metric_integer(const char* metric, int64_t value)
{
  Logger* logger = getLogger();
  logger->metric(metric, value);
}

void metric_float(const char* metric, const double value)
{
  Logger* logger = getLogger();
  logger->metric(metric, value);
}

void metric_float(const char* metric, const char* value)
{
  Logger* logger = getLogger();
  logger->metric(metric, std::stod(value));
}

void set_metrics_stage(const char* fmt)
{
  Logger* logger = getLogger();
  logger->getMetrics()->setStage(fmt);
}

void clear_metrics_stage()
{
  Logger* logger = getLogger();
  logger->getMetrics()->clearStage();
}

void push_metrics_stage(const char* fmt)
{
  Logger* logger = getLogger();
  logger->getMetrics()->pushStage(fmt);
}

std::string pop_metrics_stage()
{
  Logger* logger = getLogger();
  return logger->getMetrics()->popStage();
}

void report_metrics(const char* filter)
{
  Logger* logger = getLogger();
  logger->getMetrics()->report(filter);
}

std::string get_metric_string(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->get<std::string>(metric);
}

int64_t get_metric_integer(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->get<int64_t>(metric);
}

double get_metric_float(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->get<double>(metric);
}

void suppress_message(utl::ToolId tool, int id)
{
  Logger* logger = getLogger();
  logger->suppressMessage(tool, id);
}

void unsuppress_message(utl::ToolId tool, int id)
{
  Logger* logger = getLogger();
  logger->unsuppressMessage(tool, id);
}

}  // namespace utl
