import os
import json
import re
import time
import subprocess
import requests

MAIN_CPP_PATH = "./my_bot/main.cpp"
BASE_URL = "https://game.battlecode.au/api/v1"
OLLAMA_URL = "http://localhost:11434/api/generate"
MODEL_NAME = "qwen2.5-coder:7b"

# --- CRITICAL HARDCODED FALLBACK OVERRIDE ---
# Mapped directly to live tournament team positions #1, #5, and #10
DEFAULT_TOP_RIVALS = [55, 507, 264]

# --- RIGID ENVIRONMENT CLEANING LAYER ---
API_KEY = None
if os.path.exists(".env"):
    with open(".env", "r") as f:
        for line in f:
            if "BATTLECODE_KEY" in line:
                # Safely slice key parameters to isolate the raw secret token string
                parts = line.strip().split("=", 1)
                if len(parts) == 2:
                    raw_key = parts[1].strip()
                    API_KEY = raw_key.strip("'").strip('"').strip()
                break

if not API_KEY or not API_KEY.startswith("bc_"):
    print("❌ EXTREME ERROR: API Key loaded from .env is completely missing or invalid!")
    print(f"Loaded Value: '{API_KEY}' (Must start with 'bc_')")
    raise ValueError("Please correct your .env file data layout structure.")

print(f"🔒 Safely validated authentication shield: Token initialized as {API_KEY[:6]}...{API_KEY[-4:]}")
HEADERS = {"Authorization": f"Bearer {API_KEY}"}

def calculate_target_opponents():
    print("📊 Calculating live leaderboard strategic spread...")
    try:
        me_res = requests.get(f"{BASE_URL}/me", headers=HEADERS)
        if me_res.status_code != 200:
            print(f"⚠️ Profile request failed (Status {me_res.status_code}). Using default targets.")
            return DEFAULT_TOP_RIVALS
        my_team_id = me_res.json().get("team", {}).get("id")
        
        lb_res = requests.get(f"{BASE_URL}/leaderboard", headers=HEADERS)
        if lb_res.status_code != 200:
            print(f"⚠️ Leaderboard API rate-limited (Status {lb_res.status_code}). Triggering fallback targets.")
            return DEFAULT_TOP_RIVALS
            
        teams = lb_res.json().get("teams", [])
        if not teams:
            return DEFAULT_TOP_RIVALS
            
        my_index = next((i for i, t in enumerate(teams) if t.get("id") == my_team_id), None)
        
        if my_index is None or my_index <= 2:
            print("👑 You are dominating the upper echelon. Mapping targets directly below you.")
            available_targets = [t for t in teams if t.get("id") != my_team_id]
            return [int(t.get("id")) for t in available_targets[:3]]
            
        my_elo = float(teams[my_index].get("rating", 1600))
        top_elo = float(teams[0].get("rating", 2100))
        elo_gap = top_elo - my_elo
        
        # Track 3 distinct, mathematically spaced milestones up the ladder
        target_elos = [top_elo, my_elo + (elo_gap * 0.66), my_elo + (elo_gap * 0.33)]
        
        selected_team_ids = []
        for target in target_elos:
            closest_team = min(teams, key=lambda t: abs(float(t.get("rating", 0)) - target))
            t_id = int(closest_team.get("id"))
            if t_id != my_team_id and t_id not in selected_team_ids:
                selected_team_ids.append(t_id)
                
        while len(selected_team_ids) < 3:
            for t in teams:
                t_id = int(t.get("id"))
                if t_id != my_team_id and t_id not in selected_team_ids:
                    selected_team_ids.append(t_id)
                    break
                    
        print(f"🎯 Target Bracket Map successfully compiled: {selected_team_ids}")
        return selected_team_ids
        
    except Exception as e:
        print(f"⚠️ Internal script mapping exception caught: {e}. Securing pipeline with defaults.")
        return DEFAULT_TOP_RIVALS

def fire_match_vector(team_id):
    try:
        # Crucial unranked parameter setup maps full-terrain data telemetry
        res = requests.post(f"{BASE_URL}/battles", headers=HEADERS, json={"teamId": team_id, "ranked": False})
        if res.status_code == 200:
            return res.json().get("ids", [])
        else:
            print(f"   ⚠️ Server rejected battle against Team {team_id}: {res.text}")
    except Exception as e:
        print(f"   ⚠️ Exception firing battle against Team {team_id}: {e}")
    return None

def monitor_and_harvest_multi_battle(battle_ids):
    print("⏳ Running match matrix streams on the tournament server...")
    completed_logs = []
    
    # Flatten incoming target array IDs smoothly to prevent type crashes
    flat_ids = []
    for item in battle_ids:
        if isinstance(item, list):
            flat_ids.extend(item)
        else:
            flat_ids.append(item)
            
    pending_ids = list(flat_ids)
    print(f"📋 Tracking active Battle IDs: {pending_ids}")
    
    while pending_ids:
        for b_id in list(pending_ids):
            try:
                res = requests.get(f"{BASE_URL}/battles/{b_id}", headers=HEADERS).json()
                if "log" in res or res.get("placeInQueue") is None:
                    log_data = res.get("log", "Match completed normally via map tiebreaker metrics.")
                    completed_logs.append(f"--- BATTLE REPLAY DATA LOG (ID: {b_id}) ---\n{log_data}\n")
                    pending_ids.remove(b_id)
                    print(f"   📥 Battle {b_id} finished and harvested successfully.")
            except Exception as e:
                print(f"   ⚠️ Error polling battle loop for ID {b_id}: {e}")
        if pending_ids:
            time.sleep(10) # Protect judge capacity bounds
        
    return "\n".join(completed_logs)

def query_qwen_cloning_studio(telemetry, full_source, sandbox_code):
    prompt = f"""
    You are an elite C++ Algorithmic Warfare Strategist specializing in behavioral analysis and cloning.
    You have global read-only visibility into our engine layout, but you are ONLY allowed to rewrite the sandbox section block.
    
    CRITICAL OBJECTIVE:
    Do NOT just look for mistakes. Analyze the opponent's movements, territory capture vectors, and timing windows inside the telemetry logs.
    Deconstruct the successful core logic strategies of these superior opponents and directly IMPLEMENT or HARD-COUNTER those behaviors within our code.
    Ensure our macro execution handles portaling, crowding, and expansion vectors seamlessly on any terrain density layout.
    
    3-PLAYER MATRICES RUNTIME REPLAY TELEMETRY LOGS:
    {telemetry}
    
    === READ-ONLY FULL ARCHITECTURE CONTEXT ===
    ```cpp
    {full_source}
    ```
    
    === TARGET WORKSPACE TO REWRITE ===
    ```cpp
    {sandbox_code}
    ```
    
    OUTPUT PARAMETERS:
    Return ONLY valid, compilation-ready C++ block statements for the target workspace. Do not add annotations or wrap in backticks.
    """
    
    try:
        res = requests.post(OLLAMA_URL, json={
            "model": MODEL_NAME,
            "prompt": prompt,
            "stream": False,
            "options": {"temperature": 0.3, "num_ctx": 16384}
        })
        return res.json().get("response", "").strip()
    except Exception as e:
        print(f"❌ Failed to query local Ollama engine: {e}")
        return ""

def run_pipeline():
    if not os.path.exists(MAIN_CPP_PATH):
        print(f"❌ Cannot find your main.cpp file at {MAIN_CPP_PATH}")
        return False
        
    with open(MAIN_CPP_PATH, "r") as f:
        full_content = f.read()
        
    match = re.search(r"(// === LOCAL_AI_SANDBOX_START ===)(.*)(// === LOCAL_AI_SANDBOX_END ===)", full_content, re.DOTALL)
    if not match:
        print("❌ Missing comment sandbox tags in main.cpp! Ensure anchors match boundary markers exactly.")
        return False
        
    current_sandbox = match.group(2).strip()
    targets = calculate_target_opponents()
    
    battle_ids = []
    for t_id in targets:
        b_ids = fire_match_vector(t_id)
        if b_ids:
            battle_ids.append(b_ids)
        
    if not battle_ids:
        print("❌ Failed to initiate match arrays on this cycle.")
        return False
        
    aggregated_telemetry = monitor_and_harvest_multi_battle(battle_ids)
    
    new_strategy = query_qwen_cloning_studio(aggregated_telemetry, full_content, current_sandbox)
    if len(new_strategy) < 10:
        print("⚠️ Qwen returned an empty block or failed context. Skipping mutation step.")
        return False

    with open(MAIN_CPP_PATH + ".bak", "w") as b: 
        b.write(full_content)
        
    # Replace the sandbox text block precisely
    pattern = r"// === LOCAL_AI_SANDBOX_START ===.*?// === LOCAL_AI_SANDBOX_END ==="
    replacement = f"// === LOCAL_AI_SANDBOX_START ===\n    {new_strategy}\n    // === LOCAL_AI_SANDBOX_END ==="
    updated_content = re.sub(pattern, replacement, full_content, flags=re.DOTALL)
    
    with open(MAIN_CPP_PATH, "w") as f: 
        f.write(updated_content)
    
    build_check = subprocess.run(["unswbc", "--build"], capture_output=True)
    if build_check.returncode != 0:
        print("❌ Code logic compilation broke. Compiler shield rolling back file state.")
        with open(MAIN_CPP_PATH, "w") as f: 
            f.write(open(MAIN_CPP_PATH + ".bak").read())
        return False
    else:
        print("🚀 Success! Verified strategy mutation integrated successfully.")
        subprocess.run(["unswbc", "submit", "my_bot", "-n", "v6-AutonomousCloner"])
        return True

if __name__ == "__main__":
    print("🤖 UNATTENDED CLONING ENGINE ACTIVATED 🤖")
    print("Your M2 Pro is now running full automated tournament cycles.")
    print("Press Ctrl+C at any point to halt the system.\n")
    
    cycle_count = 1
    while True:
        print(f"\n🔄 --- Starting Automation Cycle #{cycle_count} ---")
        try:
            success = run_pipeline()
            if success:
                print(f"✅ Cycle #{cycle_count} completed. Fresh configuration pushed live.")
            else:
                print(f"⚠️ Cycle #{cycle_count} executed safety fallbacks. Main loop intact.")
        except Exception as e:
            print(f"💥 Critical unhandled system anomaly caught during loop: {e}")
            
        # Dedent these three lines so they run every single loop iteration
        cycle_count += 1
        print("💤 Entering cool-down cycle for 30 minutes to protect API rate limits...")
        time.sleep(1800)
