// Chained BFT with weighted votes. A block is final when it starts three directly linked,
// certified blocks with consecutive views. Views increase for the full epoch.
//
// - Any certified block can be a parent, and a view can have many proposals. Thus no safety rule
//   depends on the leader.
// - Faulty validators support each block and each timeout, so only their weight is in the model.
// - A validator learns each certificate and each timeout certificate at any time, or never.
// - A validator writes its state before it sends a vote or a timeout vote. A restart loses all
//   later changes.
module weighted_voting {
  type Block = { epoch: int, view: int, height: int, parent: int }
  type Vote = { block: int, validator: int }
  // `high` is the view of the highest certificate that the validator knows.
  type Timeout = { epoch: int, view: int, validator: int, high: int }
  // `root` is the final block that starts the epoch. `acted` is the last view in which the
  // validator sent a vote or a timeout vote.
  type Local = { epoch: int, root: int, view: int, acted: int, lock: int, high: int }

  pure val HONEST = Set(0, 1, 2, 3)
  // Validator 0 leaves after epoch 1, and validator 3 joins in epoch 2.
  pure val WEIGHTS = Map(
    1 -> Map(0 -> 4, 1 -> 4, 2 -> 3, 3 -> 0),
    2 -> Map(0 -> 0, 1 -> 3, 2 -> 4, 3 -> 4))
  pure val FAULTY_WEIGHT = Map(1 -> 4, 2 -> 4)
  // The faulty weight belongs to four small validators.
  pure val FAULTY_COUNT = 4
  // The last block of the ledger in each epoch. Later blocks of the epoch only make it final.
  pure val LAST_HEIGHT = Map(1 -> 1, 2 -> 9)
  pure val GENESIS = 0
  pure val MAX_VIEW = 7
  pure val MAX_EPOCH_BLOCKS = 6
  // The longest possible chain, with all blocks of both epochs.
  pure val MAX_DEPTH = 12

  var blocks: int -> Block
  var votes: Set[Vote]
  var timeouts: Set[Timeout]
  var memory: int -> Local
  var disk: int -> Local

  pure def max(a: int, b: int): int = if (a > b) a else b

  pure def weightOf(epoch: int, group: Set[int]): int =
    group.fold(0, (sum, v) => sum + WEIGHTS.get(epoch).get(v))

  // The faulty validators are part of each quorum.
  pure def quorum(epoch: int, group: Set[int]): bool = {
    val total = weightOf(epoch, HONEST) + FAULTY_WEIGHT.get(epoch)
    3 * (weightOf(epoch, group) + FAULTY_WEIGHT.get(epoch)) > 2 * total // RULE weighted quorum
  }

  def block(id: int): Block = blocks.get(id)

  // The block that starts an epoch has view 0 in that epoch.
  def viewIn(epoch: int, id: int): int = if (block(id).epoch == epoch) block(id).view else 0

  def parentView(id: int): int = viewIn(block(id).epoch, block(id).parent)

  // The certificate of a block locks the view of the parent certificate.
  def lockFrom(epoch: int, id: int): int = if (block(id).epoch == epoch) parentView(id) else 0

  def certified(id: int): bool =
    id != GENESIS and quorum(block(id).epoch, HONEST.filter(v => { block: id, validator: v }.in(votes)))

  def timedOut(epoch: int, view: int, highest: int): bool =
    quorum(epoch, HONEST.filter(v => timeouts.exists(t =>
      t.epoch == epoch and t.view == view and t.validator == v and t.high <= highest)))

  def inLedger(id: int): bool =
    id == GENESIS or block(id).height <= LAST_HEIGHT.get(block(id).epoch) // RULE no block after the last block

  def ancestors(id: int): Set[int] =
    range(0, MAX_DEPTH).foldl(Set(id), (found, _) => found.union(found.map(x => block(x).parent)))

  // Block `id` completes three consecutive views: its grandparent becomes final.
  def decides(id: int): bool = {
    val parent = block(id).parent
    val first = block(parent).parent
    val sameEpoch = and {
      block(parent).epoch == block(id).epoch,
      block(first).epoch == block(id).epoch,
    }
    and {
      certified(id),
      sameEpoch,
      certified(parent),
      certified(first),
      block(parent).view == block(first).view + 1 and block(id).view == block(parent).view + 1, // RULE consecutive views
    }
  }

  // A final block also makes its ancestors final.
  def finalBlocks: Set[int] =
    blocks.keys().filter(decides)
      .map(id => ancestors(block(block(id).parent).parent)).flatten()
      .filter(inLedger)

  action init = all {
    blocks' = Map(GENESIS -> { epoch: 0, view: 0, height: 0, parent: GENESIS }),
    votes' = Set(),
    timeouts' = Set(),
    memory' = HONEST.mapBy(_ => { epoch: 1, root: GENESIS, view: 1, acted: 0, lock: 0, high: 0 }),
    disk' = HONEST.mapBy(_ => { epoch: 1, root: GENESIS, view: 1, acted: 0, lock: 0, high: 0 }),
  }

  def canBeParent(epoch: int, id: int): bool =
    if (block(id).epoch == epoch) certified(id)
    else HONEST.exists(v => memory.get(v).epoch == epoch and memory.get(v).root == id)

  def canPropose(epoch: int, view: int, parent: int): bool = and {
    view > viewIn(epoch, parent),
    or {
      view == viewIn(epoch, parent) + 1,
      timedOut(epoch, view - 1, viewIn(epoch, parent)), // RULE highest parent after a timeout
    },
    // Two proposals in one view are sufficient for a conflict.
    blocks.keys().filter(id => block(id).epoch == epoch and block(id).view == view).size() < 2,
  }

  action propose(epoch: int, view: int, parent: int): bool = all {
    blocks.keys().filter(id => block(id).epoch == epoch).size() < MAX_EPOCH_BLOCKS,
    canBeParent(epoch, parent),
    canPropose(epoch, view, parent),
    blocks' = blocks.put(
      blocks.keys().size(),
      { epoch: epoch, view: view, height: block(parent).height + 1, parent: parent }),
    votes' = votes,
    timeouts' = timeouts,
    memory' = memory,
    disk' = disk,
  }

  def canVote(v: int, id: int): bool = and {
    memory.get(v).epoch == block(id).epoch,
    WEIGHTS.get(block(id).epoch).get(v) > 0,
    block(block(id).parent).epoch == block(id).epoch or block(id).parent == memory.get(v).root,
    block(id).view >= memory.get(v).view,
    block(id).view > memory.get(v).acted, // RULE one vote in a view
    parentView(id) >= memory.get(v).lock, // RULE lock
  }

  // The vote also accepts the parent certificate.
  def afterVote(v: int, id: int): Local = {
    val old = memory.get(v)
    {
      epoch: old.epoch,
      root: old.root,
      view: block(id).view,
      acted: block(id).view,
      lock: max(old.lock, lockFrom(old.epoch, block(id).parent)), // RULE lock at a vote
      high: max(old.high, parentView(id)),
    }
  }

  action vote(group: Set[int], id: int): bool = {
    val voters = group.filter(v => canVote(v, id))
    all {
      id != GENESIS,
      voters.size() > 0,
      blocks' = blocks,
      votes' = votes.union(voters.map(v => { block: id, validator: v })),
      timeouts' = timeouts,
      memory' = HONEST.mapBy(v => if (v.in(voters)) afterVote(v, id) else memory.get(v)),
      disk' = HONEST.mapBy(v => if (v.in(voters)) afterVote(v, id) else disk.get(v)), // SAVE vote
    }
  }

  // A validator can send its timeout vote again when it knows a newer certificate.
  action timeout(group: Set[int]): bool = {
    def timeoutOf(v: int): Timeout = {
      epoch: memory.get(v).epoch,
      view: memory.get(v).view,
      validator: v,
      high: memory.get(v).high,
    }
    val voters = group.filter(v =>
      WEIGHTS.get(memory.get(v).epoch).get(v) > 0 and not(timeoutOf(v).in(timeouts)))
    def afterTimeout(v: int): Local =
      memory.get(v).with("acted", max(memory.get(v).acted, memory.get(v).view)) // RULE no vote after a timeout
    all {
      voters.size() > 0,
      blocks' = blocks,
      votes' = votes,
      timeouts' = timeouts.union(voters.map(timeoutOf)),
      memory' = HONEST.mapBy(v => if (v.in(voters)) afterTimeout(v) else memory.get(v)),
      disk' = HONEST.mapBy(v => if (v.in(voters)) afterTimeout(v) else disk.get(v)), // SAVE timeout
    }
  }

  action learnCertificate(group: Set[int], id: int): bool = {
    val learners = group.filter(v => memory.get(v).epoch == block(id).epoch)
    def after(v: int): Local = {
      val old = memory.get(v)
      {
        epoch: old.epoch,
        root: old.root,
        view: max(old.view, block(id).view + 1),
        acted: old.acted,
        lock: max(old.lock, lockFrom(old.epoch, id)),
        high: max(old.high, block(id).view),
      }
    }
    all {
      certified(id),
      learners.size() > 0,
      blocks' = blocks,
      votes' = votes,
      timeouts' = timeouts,
      memory' = HONEST.mapBy(v => if (v.in(learners)) after(v) else memory.get(v)),
      disk' = disk,
    }
  }

  action learnTimeout(group: Set[int], epoch: int, view: int): bool = {
    val learners = group.filter(v => memory.get(v).epoch == epoch and memory.get(v).view <= view)
    all {
      timedOut(epoch, view, MAX_VIEW),
      learners.size() > 0,
      blocks' = blocks,
      votes' = votes,
      timeouts' = timeouts,
      memory' = HONEST.mapBy(v =>
        if (v.in(learners)) memory.get(v).with("view", view + 1) else memory.get(v)),
      disk' = disk,
    }
  }

  action restart(v: int): bool = all {
    memory.get(v) != disk.get(v),
    blocks' = blocks,
    votes' = votes,
    timeouts' = timeouts,
    memory' = memory.set(v, disk.get(v)),
    disk' = disk,
  }

  def endsEpoch(id: int): bool = and {
    block(id).epoch == 1,
    block(id).height == LAST_HEIGHT.get(1),
    id.in(finalBlocks), // RULE epoch starts from a final block
  }

  action startEpoch(group: Set[int], id: int): bool = {
    val starters = group.filter(v => memory.get(v).epoch == block(id).epoch)
    def started: Local = { epoch: 2, root: id, view: 1, acted: 0, lock: 0, high: 0 }
    all {
      endsEpoch(id),
      starters.size() > 0,
      blocks' = blocks,
      votes' = votes,
      timeouts' = timeouts,
      memory' = HONEST.mapBy(v => if (v.in(starters)) started else memory.get(v)),
      disk' = HONEST.mapBy(v => if (v.in(starters)) started else disk.get(v)),
    }
  }

  // Each choice uses only possible values, so that a random run reaches final blocks.
  action step = {
    nondet group = HONEST.powerset().exclude(Set(Set())).oneOf()
    any {
      {
        nondet epoch = HONEST.map(v => memory.get(v).epoch).oneOf()
        nondet parent = blocks.keys().filter(id => canBeParent(epoch, id)).oneOf()
        nondet view = 1.to(MAX_VIEW).filter(view => canPropose(epoch, view, parent)).oneOf()
        propose(epoch, view, parent)
      },
      {
        nondet id = blocks.keys()
          .filter(id => id != GENESIS and group.exists(v => canVote(v, id))).oneOf()
        vote(group, id)
      },
      {
        nondet id = blocks.keys().filter(id => certified(id)
          and group.exists(v => memory.get(v).epoch == block(id).epoch
            and memory.get(v).high < block(id).view)).oneOf()
        learnCertificate(group, id)
      },
      {
        nondet epoch = HONEST.map(v => memory.get(v).epoch).oneOf()
        nondet view = 1.to(MAX_VIEW).filter(view =>
          group.exists(v => memory.get(v).epoch == epoch and memory.get(v).view <= view)
            and timedOut(epoch, view, MAX_VIEW)).oneOf()
        learnTimeout(group, epoch, view)
      },
      timeout(group),
      {
        nondet v = HONEST.filter(v => memory.get(v) != disk.get(v)).oneOf()
        restart(v)
      },
      {
        nondet id = blocks.keys().filter(endsEpoch).oneOf()
        startEpoch(group, id)
      },
    }
  }

  // Two different final blocks cannot have one height, also if they are in different epochs.
  val noConflict =
    finalBlocks.forall(a => finalBlocks.forall(b => block(a).height == block(b).height implies a == b))

  // The two faults that votes, headers, and certificates can prove. Each conflict shows them for
  // more than 1/3 of the weight, so a correct validator must never have them, also after a restart:
  // - two votes in one view;
  // - a vote for an old parent, after a vote that shows a newer lock.
  val noHonestFault =
    votes.forall(a => votes.forall(b => or {
      a.validator != b.validator,
      a.block == b.block,
      block(a.block).epoch != block(b.block).epoch,
      block(a.block).view > block(b.block).view,
      and {
        block(a.block).view < block(b.block).view,
        parentView(b.block) >= lockFrom(block(a.block).epoch, block(a.block).parent),
      },
    }))

  // After a timeout of `view`, its highest certificate is not older than the lock of a validator
  // that can vote in the next view. Thus this validator accepts the block of a correct leader.
  val leaderCanContinue =
    HONEST.forall(v => {
      val local = memory.get(v)
      local.lock == 0 or (local.view - 1).to(MAX_VIEW).forall(view =>
        not(timedOut(local.epoch, view, local.lock - 1)))
    })

  // Reachability: each of these must be violated, or the model does not use the rule.
  val neverFinal = finalBlocks.size() == 0
  val neverFinalAfterGap =
    finalBlocks.forall(id => id == GENESIS or block(id).view == parentView(id) + 1)
  val neverDifferentHighest =
    timeouts.forall(a => timeouts.forall(b =>
      (a.epoch == b.epoch and a.view == b.view and a.validator != b.validator) implies a.high == b.high))
  val neverLockRefusesVote =
    HONEST.forall(v => blocks.keys().forall(id => not(and {
      id != GENESIS,
      block(id).epoch == memory.get(v).epoch,
      block(id).view >= memory.get(v).view,
      block(id).view > memory.get(v).acted,
      parentView(id) < memory.get(v).lock,
    })))
  val neverBlockAfterLast = blocks.keys().forall(inLedger)
  val neverSecondEpochFinal = finalBlocks.forall(id => block(id).epoch != 2)

  // Conflicts that a random run does not find. Each scenario needs one rule to be turned off.
  // With all rules, a step is not possible or the scenario has no conflict.

  action certify(group: Set[int], epoch: int, view: int, parent: int, id: int): bool =
    propose(epoch, view, parent).then(vote(group, id))

  action skipView(epoch: int, view: int): bool =
    timeout(HONEST).then(learnTimeout(HONEST, epoch, view))

  // Two branches grow in turns, and each has three certified blocks.
  run branchesInTurnsTest =
    init
      .then(certify(Set(0, 1), 1, 1, GENESIS, 1)).then(skipView(1, 1))
      .then(certify(Set(0, 1), 1, 2, GENESIS, 2)).then(skipView(1, 2))
      .then(certify(Set(0, 1), 1, 3, 1, 3)).then(skipView(1, 3))
      .then(certify(Set(0, 1), 1, 4, 2, 4)).then(skipView(1, 4))
      .then(certify(Set(0, 1), 1, 5, 3, 5)).then(skipView(1, 5))
      .then(certify(Set(0, 1), 1, 6, 4, 6))
      .expect(not(noConflict))

  // A leader goes back to the start after a block is final.
  run oldParentTest =
    init
      .then(certify(Set(0, 1), 1, 1, GENESIS, 1))
      .then(certify(Set(0, 1), 1, 2, 1, 2))
      .then(certify(Set(0, 1), 1, 3, 2, 3)).then(skipView(1, 3))
      .then(certify(Set(0, 1), 1, 4, GENESIS, 4))
      .then(certify(Set(0, 1), 1, 5, 4, 5))
      .then(certify(Set(0, 1), 1, 6, 5, 6))
      .expect(not(noConflict))

  // Four small faulty validators and one correct validator are a majority by number only.
  run countedQuorumTest =
    init
      .then(certify(Set(0), 1, 1, GENESIS, 1)).then(certify(Set(1), 1, 1, GENESIS, 2))
      .then(certify(Set(0), 1, 2, 1, 3)).then(certify(Set(1), 1, 2, 2, 4))
      .then(certify(Set(0), 1, 3, 3, 5)).then(certify(Set(1), 1, 3, 4, 6))
      .expect(not(noConflict))

  // The old committee continues after the last block, and the new committee starts from that block.
  run blockAfterLastTest =
    init
      .then(certify(Set(0, 1), 1, 1, GENESIS, 1))
      .then(certify(Set(0, 1), 1, 2, 1, 2))
      .then(certify(Set(0, 1), 1, 3, 2, 3))
      .then(certify(Set(0, 1), 1, 4, 3, 4))
      .then(startEpoch(Set(1, 2, 3), 1))
      .then(certify(Set(1, 2), 2, 1, 1, 5))
      .then(certify(Set(1, 2), 2, 2, 5, 6))
      .then(certify(Set(1, 2), 2, 3, 6, 7))
      .expect(not(noConflict))

  // The new committee starts from a block that is not final, and the old committee replaces it.
  run unfinishedEpochTest =
    init
      .then(certify(Set(0, 1), 1, 1, GENESIS, 1))
      .then(startEpoch(Set(2, 3), 1))
      .then(certify(Set(2, 3), 2, 1, 1, 2))
      .then(certify(Set(2, 3), 2, 2, 2, 3))
      .then(certify(Set(2, 3), 2, 3, 3, 4))
      .then(timeout(Set(0, 1))).then(learnTimeout(Set(0, 1), 1, 1))
      .then(certify(Set(0, 1), 1, 2, GENESIS, 5))
      .then(certify(Set(0, 1), 1, 3, 5, 6))
      .then(certify(Set(0, 1), 1, 4, 6, 7))
      .expect(not(noConflict))
}
