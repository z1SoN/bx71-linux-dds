"""Compare a hardware RF result to TransferReference's exact-pair replay."""
import argparse
import hashlib
import json
import math
from pathlib import Path


def compare(folder, output):
    measured = json.loads(output.read_text(encoding="utf-8-sig"))
    if "Result" in measured:
        measured = measured["Result"]
    assert measured["Backend"] == "PL" and measured["Mode"] == "transfer"
    fs = measured["SampleRateHz"]
    assert fs > 0 and fs == int(fs) and measured["Frames"] == 7
    ref = json.loads((folder / "reference.json").read_text())[measured["Estimator"]]
    bins = {round(p["Hz"] * 4096 / fs): p for p in ref["Bins"]}
    errors = {"gain_db": 0., "phase_deg": 0., "coherence": 0., "relative_psd": 0.}
    for point in measured["Points"]:
        q = bins[round(point["FrequencyHz"] * 4096 / fs)]
        assert abs(point["FrequencyHz"]-q["Hz"]) < 1e-7
        errors["gain_db"] = max(errors["gain_db"], abs(point["GainDb"] - q["Gain"]))
        errors["phase_deg"] = max(errors["phase_deg"], abs(math.remainder(point["PhaseDeg"] - q["Phase"], 360)))
        errors["coherence"] = max(errors["coherence"], abs(point["Coherence"] - q["Coherence"]))
        for a,b in [("ReferencePsd", "RefPsd"), ("OutputPsd", "MeasPsd")]:
            errors["relative_psd"] = max(errors["relative_psd"], abs(point[a] / q[b] - 1))
    assert measured["DelaySamples"] == ref["Delay"] == 8
    assert all(errors[k] < tol for k,tol in zip(errors,[.0001,.001,.00001,.00001])), errors
    return {"backend": "PL", "sample_rate_hz": fs, "delay_samples": measured["DelaySamples"],
            "compared_bins": len(measured["Points"]), "maximum_errors": errors,
            "paired_pcm_sha256": hashlib.sha256((folder/"xy.bin").read_bytes()).hexdigest()}


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("reference_dir", type=Path)
    parser.add_argument("board_result", type=Path)
    args = parser.parse_args()
    print(json.dumps(compare(args.reference_dir, args.board_result), indent=2))
