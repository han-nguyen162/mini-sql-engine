#!/usr/bin/env python3
"""
Generates tests/sales_large.csv: a 100,000-row CSV used to check the
performance requirement (SELECT + WHERE + ORDER BY under 50ms — see
TESTING.md). A fixed random seed makes the file reproducible, so anyone
cloning the repo can regenerate byte-identical data instead of trusting a
committed binary-ish blob.

Usage:
    python3 tests/gen_large_csv.py
"""
import csv
import random

RNG_SEED = 42
ROW_COUNT = 100_000
REGIONS = ["North", "South", "East", "West", "Central"]

def main():
    rng = random.Random(RNG_SEED)
    with open("tests/sales_large.csv", "w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["id", "region", "amount", "quantity"])
        for row_id in range(1, ROW_COUNT + 1):
            region = rng.choice(REGIONS)
            amount = round(rng.uniform(5.0, 999.99), 2)
            quantity = rng.randint(1, 50)
            writer.writerow([row_id, region, amount, quantity])

if __name__ == "__main__":
    main()
