#![no_std]

extern crate alloc;

use alloc::string::{String, ToString};

use extrachain_contract_components::{FreezeLastUnit, FungibleLedger};
use extrachain_contract_sdk::{
    ActorBytes, ActorId, BoundedString, Context, ContractCodec, ContractResult, NonZeroAmount,
    OperationReceipt, contract, require,
};

#[derive(Clone, Debug, Default, PartialEq, Eq, ContractCodec)]
struct LegacyMigration {
    ready: bool,
    source: String,
    imported_parts: u64,
    parts: u64,
    // The owner of a legacy token with a mint right keeps it; each mint stays locked on the
    // receiver, as the minted ROCC in the DAG stayed frozen.
    mint_locks: bool,
}

#[contract(version = 5, owner = "owner", upgrade = "owner")]
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct FungibleToken {
    owner: String,
    name: String,
    symbol: String,
    decimals: u8,
    mint_enabled: bool,
    ledger: FungibleLedger,
    transfers: FreezeLastUnit,
    migration: LegacyMigration,
}

#[contract]
impl FungibleToken {
    #[init]
    fn init(
        &mut self,
        context: &mut Context<'_>,
        name: BoundedString<64>,
        symbol: BoundedString<12>,
        decimals: u8,
        supply: u128,
        initial_balances: alloc::vec::Vec<(ActorId, NonZeroAmount)>,
    ) -> ContractResult<OperationReceipt> {
        require!(decimals <= 18, "Token decimals are out of range");
        self.owner = context.caller().to_string();
        self.name = name.into_string();
        self.symbol = symbol.into_string();
        self.decimals = decimals;
        self.mint_enabled = supply != 0;
        self.migration.ready = supply == 0;
        self.transfers = FreezeLastUnit::new(decimals)?;
        self.transfers.disable();

        if supply == 0 {
            require!(
                initial_balances.is_empty(),
                "Migration target must be empty"
            );
            context.emit("migration_ready", &());
            return Ok(OperationReceipt::new("migration_ready", &self.owner, 0));
        }

        let supply = NonZeroAmount::new(supply)?;

        if initial_balances.is_empty() {
            let owner = ActorId::new(self.owner.clone())?;
            return self.ledger.mint(context, owner, supply);
        }

        let mut distributed = 0_u128;
        for (actor, amount) in initial_balances {
            distributed = distributed
                .checked_add(amount.get())
                .ok_or("Migration supply overflow")?;
            self.ledger.restore_balance(actor, amount)?;
        }
        require!(
            distributed == supply.get(),
            "Migration supply does not match balances"
        );
        context.emit("migrated", &distributed);
        Ok(OperationReceipt::new(
            "migrated",
            self.owner.as_str(),
            distributed,
        ))
    }

    /// The balances come in ordered parts so that each call stays within the budget. Each
    /// balance carries its locked part. The last part checks the total supply, activates the
    /// token, and keeps the mint right with locked mints when `keep_mint` is set.
    #[call(access = "owner")]
    fn import_legacy(
        &mut self,
        context: &mut Context<'_>,
        legacy_source: ActorId,
        supply: NonZeroAmount,
        part: u64,
        parts: u64,
        balances: alloc::vec::Vec<(ActorBytes, NonZeroAmount, u128)>,
        keep_mint: bool,
    ) -> ContractResult<OperationReceipt> {
        require!(
            self.migration.ready
                && self.migration.source.is_empty()
                && (part != 0 || self.ledger.total_supply() == 0),
            "Legacy import is not allowed"
        );
        require!(
            part < parts
                && part == self.migration.imported_parts
                && (part == 0 || parts == self.migration.parts),
            "Legacy import part is out of order"
        );
        require!(!balances.is_empty(), "Legacy balances are empty");
        for (actor, amount, locked) in &balances {
            self.ledger.restore_balance_bytes(actor, *amount)?;
            self.ledger.restore_locked_bytes(actor, *locked)?;
        }
        self.migration.imported_parts = part + 1;
        self.migration.parts = parts;
        if part + 1 < parts {
            require!(
                self.ledger.total_supply() < supply.get(),
                "Migration supply does not match balances"
            );
            context.emit("migration_part", &part);
            return Ok(OperationReceipt::new(
                "migration_part",
                legacy_source.as_str(),
                self.ledger.total_supply(),
            ));
        }
        require!(
            self.ledger.total_supply() == supply.get(),
            "Migration supply does not match balances"
        );
        self.migration.ready = false;
        self.migration.source = legacy_source.as_str().to_string();
        self.mint_enabled = keep_mint;
        self.migration.mint_locks = keep_mint;
        context.emit("migrated", &self.migration.source);
        Ok(OperationReceipt::new(
            "migrated",
            self.migration.source.as_str(),
            supply.get(),
        ))
    }

    #[query]
    fn migration_ready(&self) -> ContractResult<bool> {
        Ok(self.migration.ready)
    }

    #[query]
    fn legacy_imported_parts(&self) -> ContractResult<u64> {
        Ok(self.migration.imported_parts)
    }

    #[query]
    fn legacy_source(&self) -> ContractResult<String> {
        Ok(self.migration.source.clone())
    }

    #[query]
    fn token_name(&self) -> ContractResult<String> {
        Ok(self.name.clone())
    }

    #[query]
    fn token_symbol(&self) -> ContractResult<String> {
        Ok(self.symbol.clone())
    }

    #[query]
    fn token_decimals(&self) -> ContractResult<u8> {
        Ok(self.decimals)
    }

    #[call]
    fn transfer(
        &mut self,
        context: &mut Context<'_>,
        receiver: ActorId,
        amount: NonZeroAmount,
    ) -> ContractResult<OperationReceipt> {
        require!(!self.migration.ready, "Migration target is not active");
        let sender = ActorId::new(context.caller().to_string())?;
        self.ledger
            .transfer(context, &sender, receiver, amount, &self.transfers)
    }

    #[call]
    fn approve(
        &mut self,
        context: &mut Context<'_>,
        spender: ActorId,
        amount: u128,
    ) -> ContractResult<OperationReceipt> {
        require!(!self.migration.ready, "Migration target is not active");
        let owner = ActorId::new(context.caller().to_string())?;
        self.ledger.approve(context, &owner, spender, amount)
    }

    #[call]
    fn transfer_from(
        &mut self,
        context: &mut Context<'_>,
        owner: ActorId,
        receiver: ActorId,
        amount: NonZeroAmount,
    ) -> ContractResult<OperationReceipt> {
        require!(!self.migration.ready, "Migration target is not active");
        let spender = ActorId::new(context.caller().to_string())?;
        self.ledger
            .transfer_from(context, &spender, &owner, receiver, amount, &self.transfers)
    }

    #[call(access = "owner")]
    fn mint(
        &mut self,
        context: &mut Context<'_>,
        receiver: ActorId,
        amount: NonZeroAmount,
    ) -> ContractResult<OperationReceipt> {
        require!(!self.migration.ready, "Migration target is not active");
        require!(self.mint_enabled, "Mint is disabled");
        let receipt = self.ledger.mint(context, receiver.clone(), amount)?;
        if self.migration.mint_locks {
            self.ledger.lock(context, &receiver, amount)?;
        }
        Ok(receipt)
    }

    #[call(access = "owner")]
    fn revoke_mint(&mut self, context: &mut Context<'_>) -> ContractResult<()> {
        require!(!self.migration.ready, "Migration target is not active");
        require!(self.mint_enabled, "Mint control is not available");
        self.mint_enabled = false;
        context.emit("mint_revoked", &());
        Ok(())
    }

    #[call]
    fn burn(
        &mut self,
        context: &mut Context<'_>,
        amount: NonZeroAmount,
    ) -> ContractResult<OperationReceipt> {
        require!(!self.migration.ready, "Migration target is not active");
        let owner = ActorId::new(context.caller().to_string())?;
        self.ledger.burn(context, &owner, amount)
    }

    #[query]
    fn balance_of(&self, owner: ActorId) -> ContractResult<u128> {
        self.ledger.balance_of(&owner)
    }

    #[query]
    fn allowance(&self, owner: ActorId, spender: ActorId) -> ContractResult<u128> {
        self.ledger.allowance(&owner, &spender)
    }

    #[query]
    fn locked_balance_of(&self, owner: ActorId) -> ContractResult<u128> {
        self.ledger.locked_balance(&owner)
    }

    #[migrate(from = 1, to = 2, access = "owner")]
    fn enable_freeze_last_unit(&mut self, _context: &mut Context<'_>) -> ContractResult<()> {
        self.transfers = FreezeLastUnit::new(self.decimals)?;
        Ok(())
    }
}
