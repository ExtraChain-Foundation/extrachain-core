import {
  ActorId,
  Amount,
  Contract,
  ContractEffect,
  ContractEvent,
  Decoder,
  Encoder,
  InvokeRequest,
  InvokeResponse,
  actorKey,
  stateGetAmount,
  stateSetAmount,
} from "../sdk/index";

const MAX_NAME_BYTES: i32 = 64;
const MAX_SYMBOL_BYTES: i32 = 12;
const MAX_ARGUMENT_ENTRIES: i32 = 16384;
const STATE_VERSION: u64 = 5;
const BALANCE_TAG: u8 = 0x62;
const ALLOWANCE_TAG: u8 = 0x61;
const LOCKED_TAG: u8 = 0x6c;

function readAmount(key: Uint8Array): Amount {
  const stored = stateGetAmount(key);
  if (stored === null) unreachable();
  return stored!;
}

function writeAmount(key: Uint8Array, amount: Amount): void {
  stateSetAmount(key, amount);
}

// Balances, allowances and locks are host entries. The root keeps only the token settings
// and the supply, so a call costs the same for any number of holders.
class TokenState {
  name: string = "";
  symbol: string = "";
  decimals: u8 = 0;
  owner: string = "";
  mintEnabled: bool = false;
  totalSupply: Amount = Amount.zero();
  freezeLastEnabled: bool = false;
  freezeLastUnit: Amount = Amount.one();
  migrationReady: bool = false;
  legacySource: string = "";
  importedParts: u64 = 0;
  parts: u64 = 0;
  mintLocks: bool = false;

  static decode(source: Uint8Array): TokenState | null {
    const state = new TokenState();
    if (source.length == 0) return state;
    const decoder = new Decoder(source);
    if (decoder.array() != 9 || decoder.u64() != STATE_VERSION) return null;
    state.owner = decoder.string();
    state.name = decoder.string();
    state.symbol = decoder.string();
    const decimals = decoder.u64();
    state.mintEnabled = decoder.boolean();
    if (decoder.array() != 1) return null;
    if (!decoder.valid || decimals > 255) return null;
    state.decimals = <u8>decimals;
    const supply = decoder.amount();
    if (supply === null || decoder.array() != 2) return null;
    state.totalSupply = supply;
    const freezeLastUnit = decoder.amount();
    if (freezeLastUnit === null) return null;
    state.freezeLastUnit = freezeLastUnit;
    state.freezeLastEnabled = decoder.boolean();
    if (decoder.array() != 5) return null;
    state.migrationReady = decoder.boolean();
    state.legacySource = decoder.string();
    state.importedParts = decoder.u64();
    state.parts = decoder.u64();
    state.mintLocks = decoder.boolean();
    return decoder.empty() ? state : null;
  }

  encode(): Uint8Array {
    const encoder = new Encoder();
    encoder.array(9);
    encoder.u64(STATE_VERSION);
    encoder.string(this.owner);
    encoder.string(this.name);
    encoder.string(this.symbol);
    encoder.u64(this.decimals);
    encoder.boolean(this.mintEnabled);
    encoder.array(1);
    encoder.amount(this.totalSupply);
    encoder.array(2);
    encoder.amount(this.freezeLastUnit);
    encoder.boolean(this.freezeLastEnabled);
    encoder.array(5);
    encoder.boolean(this.migrationReady);
    encoder.string(this.legacySource);
    encoder.u64(this.importedParts);
    encoder.u64(this.parts);
    encoder.boolean(this.mintLocks);
    return encoder.finish();
  }

  balance(actor: ActorId): Amount {
    return readAmount(actorKey(BALANCE_TAG, actor));
  }

  setBalance(actor: ActorId, amount: Amount): void {
    writeAmount(actorKey(BALANCE_TAG, actor), amount);
  }

  allowance(owner: ActorId, spender: ActorId): Amount {
    return readAmount(actorKey(ALLOWANCE_TAG, owner, spender));
  }

  setAllowance(owner: ActorId, spender: ActorId, amount: Amount): void {
    writeAmount(actorKey(ALLOWANCE_TAG, owner, spender), amount);
  }

  lockedBalance(actor: ActorId): Amount {
    return readAmount(actorKey(LOCKED_TAG, actor));
  }

  setLockedBalance(actor: ActorId, amount: Amount): void {
    writeAmount(actorKey(LOCKED_TAG, actor), amount);
  }

  spendable(actor: ActorId): Amount {
    const value = this.balance(actor).checkedSub(this.lockedBalance(actor));
    return value === null ? Amount.zero() : value;
  }
}

class Pair {
  constructor(public actor: ActorId, public amount: Amount) {}
}

function decodeActor(decoder: Decoder): ActorId | null {
  const value = decoder.string();
  return decoder.valid ? ActorId.parse(value) : null;
}

function parsePair(argumentsData: Uint8Array): Pair | null {
  const decoder = new Decoder(argumentsData);
  if (decoder.array() != 2) return null;
  const actor = decodeActor(decoder);
  const amount = decoder.amount();
  return actor !== null && amount !== null && decoder.empty() ? new Pair(actor, amount) : null;
}

function amountData(amount: Amount): Uint8Array {
  const encoder = new Encoder();
  encoder.amount(amount);
  return encoder.finish();
}

function receiptData(operation: string, subject: string, amount: Amount): Uint8Array {
  const encoder = new Encoder();
  encoder.array(3);
  encoder.string(operation);
  encoder.string(subject);
  encoder.amount(amount);
  return encoder.finish();
}

function unitData(): Uint8Array {
  const encoder = new Encoder();
  encoder.nil();
  return encoder.finish();
}

function boolData(value: bool): Uint8Array {
  const encoder = new Encoder();
  encoder.boolean(value);
  return encoder.finish();
}

function stringData(value: string): Uint8Array {
  const encoder = new Encoder();
  encoder.string(value);
  return encoder.finish();
}

function u64Data(value: u64): Uint8Array {
  const encoder = new Encoder();
  encoder.u64(value);
  return encoder.finish();
}

function event(topic: string, actors: Array<string>, amounts: Array<Amount>): ContractEvent {
  const encoder = new Encoder();
  encoder.array(actors.length);
  for (let index = 0; index < actors.length; ++index) {
    encoder.array(2);
    encoder.string(actors[index]);
    encoder.amount(amounts[index]);
  }
  return new ContractEvent(topic, encoder.finish());
}

function tokenEffect(contractId: string, source: ContractEvent): ContractEffect {
  return new ContractEffect("token_delta", contractId, source.topic, source.data);
}

function unit(decimals: u8): Amount | null {
  let value: u64 = 1;
  for (let index: u8 = 0; index < decimals; ++index) {
    if (value > u64.MAX_VALUE / 10) return null;
    value *= 10;
  }
  return Amount.fromU64(value);
}

class TransferResult {
  constructor(public frozen: bool) {}
}

function transfer(state: TokenState, from: ActorId, to: ActorId, amount: Amount): TransferResult | null {
  if (amount.isZero() || from.value == to.value || state.spendable(from).lessThan(amount)) return null;
  const target = state.balance(to).checkedAdd(amount);
  const source = state.balance(from).checkedSub(amount);
  if (target === null || source === null) return null;
  state.setBalance(to, target);
  state.setBalance(from, source);
  const frozen = state.freezeLastEnabled
    && state.balance(from).equals(state.freezeLastUnit)
    && state.lockedBalance(from).isZero();
  if (frozen) state.setLockedBalance(from, state.freezeLastUnit);
  return new TransferResult(frozen);
}

class Restored {
  constructor(public ok: bool, public error: string) {}
}

// In a legacy import each balance carries its locked part, which cannot be larger than the
// balance. The initial balances of a new token have no locked part.
function restoreBalances(state: TokenState, decoder: Decoder, count: i32, withLocks: bool): Restored {
  for (let index = 0; index < count; ++index) {
    if (decoder.array() != (withLocks ? 3 : 2)) return new Restored(false, "Invalid legacy balance");
    const key = decoder.actorKey(BALANCE_TAG);
    const amount = decoder.amount();
    const locked = withLocks ? decoder.amount() : Amount.zero();
    if (key === null || amount === null || locked === null || amount.isZero()) {
      return new Restored(false, "Invalid legacy balance");
    }
    if (!readAmount(key).isZero()) return new Restored(false, "The restored actor is duplicated");
    if (amount.lessThan(locked)) return new Restored(false, "The locked amount is larger than the balance");
    const supply = state.totalSupply.checkedAdd(amount);
    if (supply === null) return new Restored(false, "The restored supply is too large");
    writeAmount(key, amount);
    if (!locked.isZero()) {
      const lockedKey = key.slice(0);
      lockedKey[0] = LOCKED_TAG;
      writeAmount(lockedKey, locked);
    }
    state.totalSupply = supply;
  }
  return new Restored(true, "");
}

export class StandardFungibleContract implements Contract {
  constructor(
    private configuredName: string = "",
    private configuredSymbol: string = "",
    private configuredDecimals: u8 = 0,
    private configuredFreezeLastUnit: bool = false,
  ) {}

  invoke(request: InvokeRequest): InvokeResponse {
    const state = TokenState.decode(request.state);
    if (state === null) return InvokeResponse.failure(request.state, "Invalid token state");
    const response = this.handle(request, state);
    if (!response.ok) return response;
    response.state = state.encode();
    return response;
  }

  private handle(request: InvokeRequest, state: TokenState): InvokeResponse {
    if (request.method == "init") return this.init(request, state);
    if (request.method == "import_legacy") return this.importLegacy(request, state);
    if (request.method == "migration_ready") {
      const response = InvokeResponse.success(request.state);
      response.data = boolData(state.migrationReady);
      return response;
    }
    if (request.method == "legacy_imported_parts") {
      const response = InvokeResponse.success(request.state);
      response.data = u64Data(state.importedParts);
      return response;
    }
    if (request.method == "legacy_source") {
      const response = InvokeResponse.success(request.state);
      response.data = stringData(state.legacySource);
      return response;
    }
    if (request.method == "token_name") {
      const response = InvokeResponse.success(request.state);
      response.data = stringData(state.name);
      return response;
    }
    if (request.method == "token_symbol") {
      const response = InvokeResponse.success(request.state);
      response.data = stringData(state.symbol);
      return response;
    }
    if (request.method == "token_decimals") {
      const response = InvokeResponse.success(request.state);
      response.data = u64Data(state.decimals);
      return response;
    }
    if (state.migrationReady && (request.method == "transfer" || request.method == "approve"
        || request.method == "transfer_from" || request.method == "mint"
        || request.method == "revoke_mint" || request.method == "burn")) {
      return InvokeResponse.failure(request.state, "Migration target is not active");
    }
    if (request.method == "transfer") return this.transferCall(request, state);
    if (request.method == "approve") return this.approve(request, state);
    if (request.method == "transfer_from") return this.transferFrom(request, state);
    if (request.method == "mint") return this.mint(request, state);
    if (request.method == "revoke_mint") return this.revokeMint(request, state);
    if (request.method == "burn") return this.burn(request, state);
    if (request.method == "balance_of") return this.balanceOf(request, state);
    if (request.method == "allowance") return this.allowance(request, state);
    if (request.method == "locked_balance_of") return this.lockedBalanceOf(request, state);
    if (request.method == "authorize_upgrade") {
      const decoder = new Decoder(request.argumentsData);
      if (decoder.array() != 1) {
        return InvokeResponse.failure(request.state, "Invalid contract arguments");
      }
      const moduleHash = decoder.string();
      if (moduleHash.length != 64 || !decoder.empty()) {
        return InvokeResponse.failure(request.state, "Invalid contract arguments");
      }
      if (request.caller != state.owner) {
        return InvokeResponse.failure(request.state, "Only the owner can update the token");
      }
      const response = InvokeResponse.success(request.state);
      response.data = unitData();
      return response;
    }
    if (request.method == "migrate") return this.migrate(request, state);
    return InvokeResponse.failure(request.state, "Unknown token method");
  }

  private init(request: InvokeRequest, state: TokenState): InvokeResponse {
    if (state.owner.length != 0 || request.caller.length == 0) {
      return InvokeResponse.failure(request.state, "Token is already initialized");
    }
    const decoder = new Decoder(request.argumentsData);
    const configured = this.configuredName.length > 0;
    if (decoder.array() != (configured ? 2 : 5)) {
      return InvokeResponse.failure(request.state, "Invalid init arguments");
    }
    const name = configured ? this.configuredName : decoder.string();
    const symbol = configured ? this.configuredSymbol : decoder.string();
    const decimals = configured ? <u64>this.configuredDecimals : decoder.u64();
    const supply = decoder.amount();
    if (!decoder.valid || supply === null || name.length == 0 || name.length > MAX_NAME_BYTES
        || symbol.length == 0 || symbol.length > MAX_SYMBOL_BYTES || decimals > 18) {
      return InvokeResponse.failure(request.state, "Invalid token metadata");
    }
    const owner = ActorId.parse(request.caller);
    if (owner === null) return InvokeResponse.failure(request.state, "Actor ID is invalid");
    state.name = name;
    state.symbol = symbol;
    state.decimals = <u8>decimals;
    state.owner = request.caller;
    state.mintEnabled = true;
    const whole = unit(state.decimals);
    if (whole === null) return InvokeResponse.failure(request.state, "Invalid token decimals");
    state.freezeLastUnit = whole;
    state.freezeLastEnabled = this.configuredFreezeLastUnit;
    const response = InvokeResponse.success(request.state);
    const count = decoder.array();
    if (count < 0 || count > MAX_ARGUMENT_ENTRIES) {
      return InvokeResponse.failure(request.state, "Invalid migration balances");
    }
    if (supply.isZero()) {
      if (count != 0 || !decoder.empty()) {
        return InvokeResponse.failure(request.state, "Migration target must be empty");
      }
      state.mintEnabled = false;
      state.migrationReady = true;
      response.data = receiptData("migration_ready", request.contractId, supply);
      response.events.push(new ContractEvent("migration_ready", unitData()));
      return response;
    }
    response.data = receiptData(count > 0 ? "migrated" : "mint", request.caller, supply);
    if (count > 0) {
      const restored = restoreBalances(state, decoder, count, false);
      if (!restored.ok) return InvokeResponse.failure(request.state, restored.error);
      if (!decoder.empty() || !state.totalSupply.equals(supply)) {
        return InvokeResponse.failure(request.state, "Migration supply does not match balances");
      }
      response.events.push(new ContractEvent("migrated", unitData()));
      return response;
    }
    if (!decoder.empty()) return InvokeResponse.failure(request.state, "Invalid init arguments");
    state.totalSupply = supply;
    state.setBalance(owner, supply);
    const minted = event("mint", [owner.value], [supply]);
    response.events.push(minted);
    response.effects.push(tokenEffect(request.contractId, minted));
    return response;
  }

  // The balances come in ordered parts so that each call stays within the budget. The last
  // part checks the total supply and activates the token.
  private importLegacy(request: InvokeRequest, state: TokenState): InvokeResponse {
    if (request.caller != state.owner) {
      return InvokeResponse.failure(request.state, "Only the owner can perform this operation");
    }
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 6) return InvokeResponse.failure(request.state, "Invalid contract arguments");
    const legacySource = decodeActor(decoder);
    const supply = decoder.amount();
    const part = decoder.u64();
    const parts = decoder.u64();
    const count = decoder.array();
    if (!decoder.valid || legacySource === null || supply === null || supply.isZero()
        || count < 0 || count > MAX_ARGUMENT_ENTRIES) {
      return InvokeResponse.failure(request.state, "Invalid contract arguments");
    }
    if (!state.migrationReady || state.legacySource.length != 0 || (part == 0 && !state.totalSupply.isZero())) {
      return InvokeResponse.failure(request.state, "Legacy import is not allowed");
    }
    if (part >= parts || part != state.importedParts || (part != 0 && parts != state.parts)) {
      return InvokeResponse.failure(request.state, "Legacy import part is out of order");
    }
    if (count == 0) return InvokeResponse.failure(request.state, "Legacy balances are empty");
    const restored = restoreBalances(state, decoder, count, true);
    if (!restored.ok) return InvokeResponse.failure(request.state, restored.error);
    const keepMint = decoder.boolean();
    if (!decoder.valid) return InvokeResponse.failure(request.state, "Invalid contract arguments");
    if (!decoder.empty()) return InvokeResponse.failure(request.state, "Contract arguments have trailing data");
    state.importedParts = part + 1;
    state.parts = parts;
    const response = InvokeResponse.success(request.state);
    if (part + 1 < parts) {
      if (!state.totalSupply.lessThan(supply)) {
        return InvokeResponse.failure(request.state, "Migration supply does not match balances");
      }
      response.data = receiptData("migration_part", legacySource.value, state.totalSupply);
      response.events.push(new ContractEvent("migration_part", u64Data(part)));
      return response;
    }
    if (!state.totalSupply.equals(supply)) {
      return InvokeResponse.failure(request.state, "Migration supply does not match balances");
    }
    state.migrationReady = false;
    state.legacySource = legacySource.value;
    state.mintEnabled = keepMint;
    state.mintLocks = keepMint;
    response.data = receiptData("migrated", state.legacySource, supply);
    response.events.push(new ContractEvent("migrated", stringData(state.legacySource)));
    return response;
  }

  private transferCall(request: InvokeRequest, state: TokenState): InvokeResponse {
    const pair = parsePair(request.argumentsData);
    const caller = ActorId.parse(request.caller);
    if (pair === null || caller === null) return InvokeResponse.failure(request.state, "Invalid arguments");
    const result = transfer(state, caller, pair.actor, pair.amount);
    if (result === null) return InvokeResponse.failure(request.state, "Transfer is not allowed");
    const response = InvokeResponse.success(request.state);
    response.data = receiptData("transfer", pair.actor.value, pair.amount);
    const moved = event("transfer", [caller.value, pair.actor.value], [pair.amount, pair.amount]);
    response.events.push(moved);
    response.effects.push(tokenEffect(request.contractId, moved));
    if (result.frozen) {
      const locked = event("lock", [caller.value], [state.lockedBalance(caller)]);
      response.events.push(locked);
      response.effects.push(tokenEffect(request.contractId, locked));
    }
    return response;
  }

  private approve(request: InvokeRequest, state: TokenState): InvokeResponse {
    const pair = parsePair(request.argumentsData);
    const caller = ActorId.parse(request.caller);
    if (pair === null || caller === null || pair.actor.value == caller.value) {
      return InvokeResponse.failure(request.state, "Self approval is not allowed");
    }
    state.setAllowance(caller, pair.actor, pair.amount);
    const response = InvokeResponse.success(request.state);
    response.data = receiptData("approval", pair.actor.value, pair.amount);
    response.events.push(event("approval", [pair.actor.value], [pair.amount]));
    return response;
  }

  private transferFrom(request: InvokeRequest, state: TokenState): InvokeResponse {
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 3) return InvokeResponse.failure(request.state, "Invalid arguments");
    const owner = decodeActor(decoder);
    const receiver = decodeActor(decoder);
    const amount = decoder.amount();
    const spender = ActorId.parse(request.caller);
    if (owner === null || receiver === null || spender === null || amount === null || !decoder.empty()
        || state.allowance(owner, spender).lessThan(amount)) {
      return InvokeResponse.failure(request.state, "Allowance is too small");
    }
    const result = transfer(state, owner, receiver, amount);
    if (result === null) return InvokeResponse.failure(request.state, "Transfer is not allowed");
    const allowance = state.allowance(owner, spender).checkedSub(amount);
    if (allowance === null) return InvokeResponse.failure(request.state, "Allowance is too small");
    state.setAllowance(owner, spender, allowance);
    const response = InvokeResponse.success(request.state);
    response.data = receiptData("transfer", receiver.value, amount);
    const moved = event("transfer", [owner.value, receiver.value], [amount, amount]);
    response.events.push(moved);
    response.effects.push(tokenEffect(request.contractId, moved));
    if (result.frozen) {
      const locked = event("lock", [owner.value], [state.lockedBalance(owner)]);
      response.events.push(locked);
      response.effects.push(tokenEffect(request.contractId, locked));
    }
    return response;
  }

  private mint(request: InvokeRequest, state: TokenState): InvokeResponse {
    const pair = parsePair(request.argumentsData);
    if (pair === null || request.caller != state.owner || !state.mintEnabled || pair.amount.isZero()) {
      return InvokeResponse.failure(request.state, "Mint is not allowed");
    }
    const supply = state.totalSupply.checkedAdd(pair.amount);
    const balance = state.balance(pair.actor).checkedAdd(pair.amount);
    if (supply === null || balance === null) return InvokeResponse.failure(request.state, "Supply overflow");
    state.totalSupply = supply;
    state.setBalance(pair.actor, balance);
    const response = InvokeResponse.success(request.state);
    response.data = receiptData("mint", pair.actor.value, pair.amount);
    const minted = event("mint", [pair.actor.value], [pair.amount]);
    response.events.push(minted);
    response.effects.push(tokenEffect(request.contractId, minted));
    if (state.mintLocks) {
      const locked = state.lockedBalance(pair.actor).checkedAdd(pair.amount);
      if (locked === null) return InvokeResponse.failure(request.state, "Supply overflow");
      state.setLockedBalance(pair.actor, locked);
      const lockedEvent = event("lock", [pair.actor.value], [locked]);
      response.events.push(lockedEvent);
      response.effects.push(tokenEffect(request.contractId, lockedEvent));
    }
    return response;
  }

  private revokeMint(request: InvokeRequest, state: TokenState): InvokeResponse {
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 0 || !decoder.empty() || request.caller != state.owner || !state.mintEnabled) {
      return InvokeResponse.failure(request.state, "Mint control is not available");
    }
    state.mintEnabled = false;
    const response = InvokeResponse.success(request.state);
    response.data = unitData();
    response.events.push(new ContractEvent("mint_revoked", unitData()));
    return response;
  }

  private burn(request: InvokeRequest, state: TokenState): InvokeResponse {
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 1) return InvokeResponse.failure(request.state, "Invalid arguments");
    const amount = decoder.amount();
    const caller = ActorId.parse(request.caller);
    if (amount === null || caller === null || amount.isZero() || !decoder.empty()
        || state.spendable(caller).lessThan(amount)) {
      return InvokeResponse.failure(request.state, "Burn is not allowed");
    }
    const balance = state.balance(caller).checkedSub(amount);
    const supply = state.totalSupply.checkedSub(amount);
    if (balance === null || supply === null) return InvokeResponse.failure(request.state, "Burn is not allowed");
    state.setBalance(caller, balance);
    state.totalSupply = supply;
    const response = InvokeResponse.success(request.state);
    response.data = receiptData("burn", caller.value, amount);
    const burned = event("burn", [caller.value], [amount]);
    response.events.push(burned);
    response.effects.push(tokenEffect(request.contractId, burned));
    return response;
  }

  private balanceOf(request: InvokeRequest, state: TokenState): InvokeResponse {
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 1) return InvokeResponse.failure(request.state, "Invalid arguments");
    const actor = decodeActor(decoder);
    if (actor === null || !decoder.empty()) return InvokeResponse.failure(request.state, "Invalid arguments");
    const response = InvokeResponse.success(request.state);
    response.data = amountData(state.balance(actor));
    return response;
  }

  private allowance(request: InvokeRequest, state: TokenState): InvokeResponse {
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 2) return InvokeResponse.failure(request.state, "Invalid arguments");
    const owner = decodeActor(decoder);
    const spender = decodeActor(decoder);
    if (owner === null || spender === null || !decoder.empty()) {
      return InvokeResponse.failure(request.state, "Invalid arguments");
    }
    const response = InvokeResponse.success(request.state);
    response.data = amountData(state.allowance(owner, spender));
    return response;
  }

  private lockedBalanceOf(request: InvokeRequest, state: TokenState): InvokeResponse {
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 1) return InvokeResponse.failure(request.state, "Invalid arguments");
    const actor = decodeActor(decoder);
    if (actor === null || !decoder.empty()) return InvokeResponse.failure(request.state, "Invalid arguments");
    const response = InvokeResponse.success(request.state);
    response.data = amountData(state.lockedBalance(actor));
    return response;
  }

  private migrate(request: InvokeRequest, state: TokenState): InvokeResponse {
    if (request.caller != state.owner) return InvokeResponse.failure(request.state, "Only the owner can update the token");
    const decoder = new Decoder(request.argumentsData);
    if (decoder.array() != 0) return InvokeResponse.failure(request.state, "Invalid freeze policy");
    state.freezeLastEnabled = true;
    if (!decoder.empty()) return InvokeResponse.failure(request.state, "Invalid freeze policy");
    const response = InvokeResponse.success(request.state);
    response.data = unitData();
    return response;
  }
}
