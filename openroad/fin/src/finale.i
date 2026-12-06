// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

%{
#include "ord/OpenRoad.hh"
#include "fin/Finale.h"

%}

%include "../../Exception.i"
%include <std_string.i>
%include <std_vector.i>
%template(FinAreaCoordinates) std::vector<double>;
%template(FinLayerNames) std::vector<std::string>;

%inline %{

void
set_density_fill_debug_cmd()
{
  auto *finale = ord::OpenRoad::openRoad()->getFinale();
  finale->setDebug();
}

void
density_fill_cmd(const char* rules_filename,
                 const odb::Rect& fill_area)
{
  auto *finale = ord::OpenRoad::openRoad()->getFinale();
  finale->densityFill(rules_filename, fill_area);
}

void
lp_fill_cmd(const char* rules_filename,
            const char* objective,
            const char* solver,
            int solver_threads,
            int num_threads,
            double window_size,
            int resolution,
            double min_density,
            double max_density,
            double min_tile_density,
            double max_tile_density,
            const std::vector<double>& area)
{
  fin::LPFillOptions options;
  options.area = area;
  options.rules_file = rules_filename;
  options.objective = objective;
  options.solver = solver;
  options.solver_threads = solver_threads;
  options.num_threads = num_threads;
  options.window_size = window_size;
  options.resolution = resolution;
  options.min_density = min_density;
  options.max_density = max_density;
  options.min_tile_density = min_tile_density;
  options.max_tile_density = max_tile_density;
  ord::OpenRoad::openRoad()->getFinale()->lpFill(options);
}

void
discrete_density_check_cmd(double window_size,
                           int resolution,
                           int num_threads,
                           const std::vector<std::string>& layers,
                           double min_density,
                           double max_density,
                           const std::vector<double>& area)
{
  fin::DiscreteDensityCheckOptions options;
  options.area = area;
  options.window_size = window_size;
  options.resolution = resolution;
  options.num_threads = num_threads;
  options.layers = layers;
  options.min_density = min_density;
  options.max_density = max_density;
  ord::OpenRoad::openRoad()->getFinale()->discreteDensityCheck(options);
}

void
continuous_density_check_cmd(double window_size,
                             const std::vector<std::string>& layers,
                             const std::vector<double>& area)
{
  fin::ContinuousDensityCheckOptions options;
  options.area = area;
  options.window_size = window_size;
  options.layers = layers;
  ord::OpenRoad::openRoad()->getFinale()->continuousDensityCheck(options);
}

%} // inline

