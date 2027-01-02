# Matching Rules

## Order Types

### Limit Orders

All orders are limit orders. There are no market orders - marketable flow uses marketable limit orders.

### Time in Force

| TIF | Behavior |
|-----|----------|
| GTC | Good Till Cancel - rests until filled or canceled |
| IOC | Immediate or Cancel - any unfilled portion is canceled |
| FOK | Fill or Kill - must fill completely or reject |

## Priority

1. **Price priority**: Best price trades first
   - For bids: highest price first
   - For asks: lowest price first

2. **Time priority**: Within a price level, FIFO order
   - Earlier orders have priority
   - Replace that changes price loses priority
   - Replace that increases quantity loses priority
   - Replace that only decreases quantity keeps priority

## Matching Algorithm

### Step 1: Validate

- Check instrument exists
- Check price within band
- Check quantity > 0
- Check no duplicate order ID

### Step 2: Check Risk

- Verify quantity limits
- Verify notional limits
- Verify open order limits
- Verify position limits
- Check kill switch

### Step 3: Match (for marketable orders)

For a marketable buy:
1. Find best ask (lowest price)
2. If limit price >= best ask price, match
3. Continue until order filled or no matching asks

For a marketable sell:
1. Find best bid (highest price)
2. If limit price <= best bid price, match
3. Continue until order filled or no matching bids

### Step 4: Rest (for GTC with remainder)

- Add to appropriate price level
- Assign timestamp
- Add to order index

## Self-Trade Prevention

When an aggressive order would match against a resting order from the same client:

1. Cancel the aggressive remainder
2. Do not execute the trade
3. Return rejection

Policy: Cancel aggressor, preserve passive order.

## FOK Handling

For Fill-or-Kill orders:

1. Validate incoming fields and risk before entering the matching path.
2. Walk opposing occupied price levels in price-time order, recording each passive slot and positive quantity in a bounded plan. Stop at the limit, a self-trade obstacle, or exhausted liquidity.
3. Reject without mutation if the plan cannot cover the full quantity. If it can, apply the same plan under the single matching-thread ownership of the book. Do not re-traverse mutable FIFO state to choose a different set of fills.

For a valid book, each visited passive order appears at most once because the plan follows FIFO links at each distinct price. Each planned fill is at most the remaining passive and aggressive quantities, and the plan completes exactly when their sum equals the requested quantity. A fully consumed passive is removed before the next planned FIFO element is applied. Consequently a valid complete plan cannot leave an aggressive remainder. Rejections do not allocate a resting slot, consume a match ID or modify existing orders.

The plan and match-result buffers reserve capacity once for the maximum number of live orders. A rejected FOK visits at most that many orders plus occupied price-level scanning; a successful FOK applies at most one fill per planned order. This is a structural bound, not a measured latency claim. The native test compares 900 independent literal price-time cases across both sides, self-trade positions, price limits, and demands, and checks rejected-state digests, match IDs and the next FIFO fill. The same-side aggregate overflow check applies to GTC resting orders, not IOC or FOK (neither can rest).

## Replace Semantics

A replace operation:

1. Creates a new order ID
2. Retires the old order ID
3. If price changes: loses priority
4. If quantity increases: loses priority
5. If quantity decreases only: keeps priority

Replace is atomic with respect to validation and zero-fill self-trade rejection. Before retiring the original, the engine checks the first opposing FIFO order at the proposed limit. A zero-fill self-trade rejection preserves the original order ID, quantity, price, and time priority; canceling a same-side order would not change that opposing head. An accepted replacement that executes against another client before reaching its own passive order may retain those fills and cancel the aggressive remainder under the existing self-trade policy. The native regression checks both sides, full resting capacity, exact state digest, and the next actual FIFO fill.

## Edge Cases

### Crossing the Spread

When a new order would cross the spread:
- It matches aggressively first
- Any remainder rests as a limit order

### Empty Book

When the book is empty:
- A new GTC order rests immediately; IOC cancels and FOK rejects
- No matching occurs

### IOC with No Liquidity

When an IOC order finds no matching liquidity:
- It is immediately canceled
- Returns with filled_quantity = 0

### Duplicate Order ID

When a new order has a duplicate order ID:
- Reject with DuplicateOrderId
- No state change

### Cancel Non-Existent Order

When canceling an order that doesn't exist:
- Reject with OrderNotFound
- No state change

## Aggregate depth width

An individual price level holds at most the unsigned 32-bit quantity range.
A sum over independent levels can exceed that range without any per-level
overflow. The optimized book, reference book, and reconstructed client book
therefore expose side-wide depth as an unsigned 64-bit sum, while preserving
32-bit order quantities, price-level checks, and wire fields. The engine's
configured order capacity bounds this total below the 64-bit limit. A native
fixture places two maximum-quantity orders on separate prices on each side
and compares all three books against the literal 8,589,934,590-lot sum, then
cancels one level and checks the reduced total. This does not change the
admission, matching, or persistence format.
