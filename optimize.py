#!/usr/bin/env python3
"""
UNSW Battlecode - Sea Dragons
Multi-Threaded Real-Valued Genetic Optimizer with BLX-alpha Crossover & Adaptive Annealing
"""

import os
import sys
import json
import random
import shutil
import subprocess
import glob
import re
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
POPULATION_SIZE = 8       # 8 bots per generation (4 pairs parallelized)
GENERATIONS = 30          # Number of evolutionary generations
PARALLEL_WORKERS = max(1, os.cpu_count() - 1)  # Utilize all CPU cores safely
MATCH_TIMEOUT = 40        # Max seconds per match

TOOLKIT_CMD = "unswbc"
BASE_BOT_DIR = "./my_bot"
RUN_DIR = "./evo_workspace"
MAPS_DIR = "./maps"
CHAMPION_DIR = os.path.join(RUN_DIR, "champion")

# Baseline Genome including both legacy and new tactical variables
BASELINE_GENOME = {
    "weight_space": 5.65,
    "weight_open_exit_1": -119.48,
    "weight_barren_penalty": -14.87,
    "weight_pearl_base": 48.96,
    "weight_pearl_midgame": 113.36,
    "weight_pearl_len3": 1.35,
    "weight_pearl_graveyard": 2.11,
    "weight_pearl_congested": 0.38,
    "weight_pearl_path_mult": 380.0,
    "weight_spawner_starve": 160.0,
    "weight_frontier_scale": 176.5,
    "weight_momentum": 65.0,
    "weight_center_rush": 450.0,
    "weight_quadrant_bias": 80.0,
    "weight_lane_conquest": 220.0,
    "weight_portal_scout": 148.3,
    "weight_portal_seek": 250.0,
    "weight_evasion_reach1": -3194.79,
    "weight_teammate_repulsion1": -3074.0,
    "weight_teammate_repulsion2": -400.0,
    "weight_wolfpack_intercept": 24.84,
    "weight_kamikaze_behemoth": 3500.0,
}

# Mutation boundaries: (min_value, max_value, base_sigma)
PARAM_BOUNDS = {
    "weight_space": (0.5, 12.0, 0.8),
    "weight_open_exit_1": (-800.0, -30.0, 50.0),
    "weight_barren_penalty": (-80.0, -5.0, 8.0),
    "weight_pearl_base": (20.0, 200.0, 20.0),
    "weight_pearl_midgame": (60.0, 350.0, 30.0),
    "weight_pearl_len3": (1.0, 4.0, 0.4),
    "weight_pearl_graveyard": (1.0, 4.0, 0.3),
    "weight_pearl_congested": (0.1, 0.9, 0.1),
    "weight_pearl_path_mult": (150.0, 600.0, 40.0),
    "weight_spawner_starve": (60.0, 300.0, 25.0),
    "weight_frontier_scale": (50.0, 300.0, 25.0),
    "weight_momentum": (20.0, 150.0, 15.0),
    "weight_center_rush": (150.0, 700.0, 50.0),
    "weight_quadrant_bias": (20.0, 180.0, 15.0),
    "weight_lane_conquest": (80.0, 350.0, 25.0),
    "weight_portal_scout": (50.0, 600.0, 40.0),
    "weight_portal_seek": (100.0, 500.0, 35.0),
    "weight_evasion_reach1": (-8000.0, -1000.0, 500.0),
    "weight_teammate_repulsion1": (-8000.0, -1000.0, 500.0),
    "weight_teammate_repulsion2": (-1200.0, -100.0, 80.0),
    "weight_wolfpack_intercept": (10.0, 80.0, 8.0),
    "weight_kamikaze_behemoth": (1000.0, 6000.0, 400.0),
}

# ---------------------------------------------------------------------------
# Genetic Operators
# ---------------------------------------------------------------------------
def mutate_genome(parent, annealing_factor=1.0):
    """
    Gaussian mutation with simulated-annealing variance reduction.
    """
    child = dict(parent)
    keys_to_mutate = random.sample(list(PARAM_BOUNDS.keys()), k=random.randint(4, 7))
    for k in keys_to_mutate:
        low, high, base_std = PARAM_BOUNDS[k]
        std = base_std * annealing_factor
        val = child[k] + random.gauss(0, std)
        child[k] = max(low, min(high, round(val, 2)))
    return child

def blx_alpha_crossover(parent_a, parent_b, alpha=0.15):
    """
    Blend Crossover (BLX-alpha) for real-valued genomes.
    Explores continuous interpolation and slight extrapolation.
    """
    child = {}
    for k in parent_a:
        v1, v2 = parent_a[k], parent_b[k]
        low_p, high_p = min(v1, v2), max(v1, v2)
        diff = high_p - low_p
        
        lower_bound = low_p - alpha * diff
        upper_bound = high_p + alpha * diff
        
        val = random.uniform(lower_bound, upper_bound)
        min_lim, max_lim, _ = PARAM_BOUNDS[k]
        child[k] = max(min_lim, min(max_lim, round(val, 2)))
    return child

# ---------------------------------------------------------------------------
# Workspace & Compilation Management
# ---------------------------------------------------------------------------
def write_bot_files(folder, genome):
    content = ["#pragma once\n", "struct HyperParams {\n"]
    for k, v in genome.items():
        content.append(f"    double {k} = {v};\n")
    content.append("};\n")
    
    with open(os.path.join(folder, "params.hpp"), "w") as f:
        f.writelines(content)

    main_cpp = os.path.join(folder, "main.cpp")
    if os.path.exists(main_cpp):
        os.utime(main_cpp, None)

def precompile_bot(bot_folder, sample_map):
    """
    Runs a 1-round dummy execution to trigger make/g++ sequentially,
    preventing parallel compile race conditions.
    """
    cmd = [TOOLKIT_CMD, "run", "--no-replay", sample_map, bot_folder, bot_folder]
    try:
        subprocess.run(cmd, capture_output=True, text=True, timeout=25)
    except Exception as e:
        pass

# ---------------------------------------------------------------------------
# Match Engine & Output Parsing
# ---------------------------------------------------------------------------
def parse_winner(output_text):
    text = output_text.lower()
    
    # Check for direct Team A victory
    if re.search(r"team\s*a\s*(won|wins|victorious|is the winner)", text) or "winner: team a" in text:
        return 1
    # Check for direct Team B victory
    if re.search(r"team\s*b\s*(won|wins|victorious|is the winner)", text) or "winner: team b" in text:
        return -1
    
    # Tie/Draw detection
    if "draw" in text or "tied" in text or "game tied" in text:
        return 0

    return 0

def run_match_task(task):
    """
    Worker task for parallel execution pool.
    """
    map_path, bot_a_dir, bot_b_dir, id_a, id_b, match_tag = task
    cmd = [TOOLKIT_CMD, "run", "--no-replay", map_path, bot_a_dir, bot_b_dir]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=MATCH_TIMEOUT)
        combined_output = res.stdout + "\n" + res.stderr
        winner = parse_winner(combined_output)
        return (id_a, id_b, winner, combined_output, map_path, match_tag)
    except subprocess.TimeoutExpired:
        return (id_a, id_b, 0, "TIMEOUT", map_path, match_tag)
    except Exception as e:
        return (id_a, id_b, 0, f"EXCEPTION: {e}", map_path, match_tag)

# ---------------------------------------------------------------------------
# Main Evolution Loop
# ---------------------------------------------------------------------------
def main():
    os.makedirs(RUN_DIR, exist_ok=True)

    # 1. Verify Maps
    map_files = glob.glob(os.path.join(MAPS_DIR, "*.map"))
    if not map_files:
        print(f"ERROR: No .map files found in {MAPS_DIR}! Run 'unswbc maps' first.")
        return
    print(f"Loaded {len(map_files)} benchmark maps: {[os.path.basename(m) for m in map_files]}")

    # 2. Check for Previous Best Params to Seed Evolution
    best_json_path = "best_params.json"
    if os.path.exists(best_json_path):
        try:
            with open(best_json_path, "r") as f:
                saved_params = json.load(f)
                for k in BASELINE_GENOME:
                    if k in saved_params:
                        BASELINE_GENOME[k] = saved_params[k]
            print(f">>> Seeded initial population with previously saved {best_json_path} <<<")
        except Exception:
            pass

    # Initialize Population
    population = [dict(BASELINE_GENOME)]
    for _ in range(POPULATION_SIZE - 1):
        population.append(mutate_genome(BASELINE_GENOME, annealing_factor=1.2))

    best_overall_genome = dict(BASELINE_GENOME)
    best_overall_score = -1

    for gen in range(1, GENERATIONS + 1):
        gen_start_time = time.time()
        annealing_factor = max(0.4, 1.0 - 0.6 * (gen / GENERATIONS))

        print(f"\n========================================================")
        print(f"   STARTING GENERATION {gen}/{GENERATIONS} (Sigma Scale: {annealing_factor:.2f})")
        print(f"========================================================")

        scores = [0] * POPULATION_SIZE
        bot_folders = []

        # A. Setup Candidate Folders
        for i, genome in enumerate(population):
            folder = os.path.join(RUN_DIR, f"candidate_{i}")
            if os.path.exists(folder):
                shutil.rmtree(folder)
            shutil.copytree(BASE_BOT_DIR, folder)
            write_bot_files(folder, genome)
            bot_folders.append(folder)

        # B. Sequential Precompilation (Ensures build locks don't collide in parallel)
        sample_map = map_files[0]
        print(f"Pre-compiling {POPULATION_SIZE} candidate binaries sequentially...")
        for i in range(POPULATION_SIZE):
            precompile_bot(bot_folders[i], sample_map)

        # C. Build Match Tasks (Round-Robin with Mirrored Sides)
        match_tasks = []
        for i in range(POPULATION_SIZE):
            for j in range(i + 1, POPULATION_SIZE):
                chosen_map = random.choice(map_files)
                # Match 1: i as A, j as B
                match_tasks.append((chosen_map, bot_folders[i], bot_folders[j], i, j, "A vs B"))
                # Match 2: j as A, i as B (Swapped sides for fairness)
                match_tasks.append((chosen_map, bot_folders[j], bot_folders[i], j, i, "B vs A"))

        print(f"Running {len(match_tasks)} matches across {PARALLEL_WORKERS} parallel threads...")

        # D. Execute Matches in Parallel
        matches_played = 0
        decisive_matches = 0
        sample_output = ""

        with ThreadPoolExecutor(max_workers=PARALLEL_WORKERS) as executor:
            future_to_task = {executor.submit(run_match_task, t): t for t in match_tasks}
            
            for future in as_completed(future_to_task):
                id_a, id_b, winner, output, map_p, tag = future.result()
                matches_played += 1
                if not sample_output and output:
                    sample_output = output

                map_name = os.path.basename(map_p)
                if winner == 1:
                    scores[id_a] += 3
                    decisive_matches += 1
                    print(f"  [+] Bot {id_a} DEFEATED Bot {id_b} on {map_name} ({tag})")
                elif winner == -1:
                    scores[id_b] += 3
                    decisive_matches += 1
                    print(f"  [+] Bot {id_b} DEFEATED Bot {id_a} on {map_name} ({tag})")
                else:
                    scores[id_a] += 1
                    scores[id_b] += 1
                    print(f"  [-] Bot {id_a} TIED Bot {id_b} on {map_name} ({tag})")

        # Diagnostics if parsing issues arise
        if decisive_matches == 0:
            print("\n[WARNING]: 0 decisive wins recorded! Inspecting raw CLI engine output below:")
            print("----------------- ENGINE LOG SAMPLE -----------------")
            print(sample_output[:600] if sample_output else "(Output stream was completely empty)")
            print("-----------------------------------------------------\n")

        # E. Rank Generation
        ranked_indices = sorted(range(POPULATION_SIZE), key=lambda x: scores[x], reverse=True)
        top_idx = ranked_indices[0]
        top_score = scores[top_idx]
        top_genome = population[top_idx]

        gen_elapsed = time.time() - gen_start_time
        print(f"\n--- Gen {gen} Complete in {gen_elapsed:.1f}s ---")
        print(f"Top Performer: Candidate {top_idx} with {top_score} pts (Decisive matches: {decisive_matches}/{matches_played})")

        # F. Preserve Best Overall Genome
        if top_score > best_overall_score or decisive_matches > 0:
            best_overall_score = top_score
            best_overall_genome = top_genome
            with open("best_params.json", "w") as f:
                json.dump(best_overall_genome, f, indent=4)
            write_bot_files(BASE_BOT_DIR, best_overall_genome)
            print(">>> Saved new champion parameters to best_params.json and my_bot/params.hpp <<<")

        # G. Breeding & Next Generation Construction
        # Elitism: Keep top 2 unconditionally
        next_population = [
            dict(population[ranked_indices[0]]),
            dict(population[ranked_indices[1]])
        ]

        # Fill remaining slots using Tournament Selection + BLX-alpha Crossover
        while len(next_population) < POPULATION_SIZE:
            # Tournament selection between 3 random contenders
            contenders_a = random.sample(ranked_indices, k=3)
            contenders_b = random.sample(ranked_indices, k=3)
            parent_a = population[min(contenders_a, key=lambda idx: -scores[idx])]
            parent_b = population[min(contenders_b, key=lambda idx: -scores[idx])]

            child = blx_alpha_crossover(parent_a, parent_b, alpha=0.15)
            child = mutate_genome(child, annealing_factor=annealing_factor)
            next_population.append(child)

        population = next_population

    print("\n========================================================")
    print("   GENETIC OPTIMIZATION COMPLETE!")
    print(f"   Best Parameters saved to best_params.json")
    print("========================================================")

if __name__ == "__main__":
    main()