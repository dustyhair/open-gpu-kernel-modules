#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Edgecast Cloud LLC
# SPDX-License-Identifier: MIT

"""Regression model for the checked NVKMS VideoMemory wrapper handoff."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import copy
import unittest


ROOT = Path(__file__).resolve().parents[3]
VIDEO_MEM = ROOT / "src/nvidia/src/kernel/mem_mgr/video_mem.c"
MEM = ROOT / "src/nvidia/src/kernel/mem_mgr/mem.c"
CONTEXT_DMA = ROOT / "src/nvidia/src/kernel/gpu/mem_mgr/context_dma.c"
RS_RESOURCE = ROOT / "src/nvidia/src/libraries/resserv/src/rs_resource.c"


def function_body(source: str, name: str) -> str:
    start = source.index(name)
    brace = source.index("{", start)
    depth = 0
    for end in range(brace, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start : end + 1]
    raise AssertionError(f"unterminated function {name}")


@dataclass
class Wrapper:
    handle: int
    owner: bool
    memory_ref: int
    constructed: bool = True
    registered: bool = False
    rpc_alloc: bool = False
    hw: bool = False


@dataclass
class Group:
    descriptor_refs: int = 3
    duplicates: int = 2
    children: int = 1
    pma_refs: int = 2
    remote: str = "LOCAL"
    pma_owner: int = 0x1006E
    hw_refs: int = 0
    hw_eligible: bool = True
    context_owner: int = 0x1006F
    context_forward: bool = True
    context_back: bool = True
    context_parent: bool = True
    page_frees: int = 0
    detached: set[int] | None = None
    wrappers: list[Wrapper] | None = None

    def __post_init__(self) -> None:
        if self.detached is None:
            self.detached = set()
        if self.wrappers is None:
            self.wrappers = [
                Wrapper(0x1006E, True, 1, hw=self.hw_refs != 0),
                Wrapper(0x1006F, False, 0, hw=self.hw_refs != 0),
            ]

    def validate(self, handle: int) -> None:
        if handle in self.detached:
            return
        assert self.remote == "LOCAL"
        assert self.duplicates == 2
        assert self.pma_refs == 2
        context_shape = self.descriptor_refs == 3 and self.children == 1
        rollback_shape = (
            self.descriptor_refs == 2
            and self.children == 0
            and not next(w for w in self.wrappers
                         if w.handle == handle).owner
        )
        assert context_shape or rollback_shape
        assert len(self.wrappers) == self.duplicates
        assert sum(w.owner for w in self.wrappers) == 1
        owner = next(w for w in self.wrappers if w.owner)
        assert owner.memory_ref == 1
        assert all(w.memory_ref == 0 for w in self.wrappers if not w.owner)
        assert self.pma_owner == owner.handle
        assert all(w.constructed and not w.registered and not w.rpc_alloc
                   for w in self.wrappers)
        survivor = next(w for w in self.wrappers if w.handle != handle)
        if context_shape:
            assert self.context_owner == survivor.handle
            assert self.context_forward
            assert self.context_back
            assert self.context_parent
        else:
            assert self.context_owner == 0
            assert not self.context_forward
            assert not self.context_back
            assert not self.context_parent
        if self.hw_refs:
            assert self.hw_refs == self.duplicates
            assert self.hw_eligible
            assert all(w.hw for w in self.wrappers)
        else:
            assert not any(w.hw for w in self.wrappers)

    def release_wrapper(self, handle: int, *, release: bool = True,
                        btree_ok: bool = True) -> None:
        self.validate(handle)
        if not release or handle in self.detached:
            return
        if not btree_ok:
            raise RuntimeError("btree unlink")
        retiring = next(w for w in self.wrappers if w.handle == handle)
        survivor = next(w for w in self.wrappers if w.handle != handle)
        if self.hw_refs:
            self.hw_refs -= 1
            retiring.hw = False
        if retiring.owner:
            retiring.owner = False
            retiring.memory_ref = 0
            survivor.owner = True
            survivor.memory_ref = 1
            self.pma_owner = survivor.handle
        retiring.constructed = False
        self.wrappers.remove(retiring)
        self.duplicates -= 1
        self.detached.add(handle)

        # The VideoMemory destructor drops this wrapper's PMA/memdesc refs.
        self.pma_refs -= 1
        self.descriptor_refs -= 1
        if self.pma_refs == 0:
            self.page_frees += 1

    def destroy_child(self) -> None:
        assert self.children > 0
        self.children -= 1
        self.descriptor_refs -= 1

    def fail_context_registration(self) -> None:
        self.destroy_child()
        self.context_owner = 0
        self.context_forward = False
        self.context_back = False
        self.context_parent = False

    def final_release(self) -> None:
        assert self.duplicates == self.pma_refs == self.descriptor_refs == 1
        assert self.children == 0
        owner = self.wrappers[0]
        assert owner.owner and owner.memory_ref == 1
        assert self.pma_owner == owner.handle
        if self.hw_refs:
            assert self.hw_refs == 1 and self.hw_eligible
            self.hw_refs = 0
        self.duplicates = self.pma_refs = self.descriptor_refs = 0
        self.wrappers.clear()
        self.page_frees += 1


class SourceContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = VIDEO_MEM.read_text()
        cls.mem_source = MEM.read_text()
        cls.context_dma_source = CONTEXT_DMA.read_text()
        cls.rs_resource_source = RS_RESOURCE.read_text()
        cls.helper = function_body(
            cls.source, "_vidmemPrepareSharedLocalWrapperFreeChecked")
        cls.prepare = function_body(
            cls.source, "vidmemPrepareFreeRetireChecked")
        cls.commit = function_body(
            cls.mem_source, "NV_STATUS\nmemDetachLocalFbWrapperChecked")
        cls.after_tls = function_body(
            cls.mem_source, "memCommitSysmemFreeAfterTlsChecked")
        cls.child_validator = function_body(
            cls.mem_source,
            "NV_STATUS\nmemValidateLocalFbWrapperChildChecked")
        cls.rollback_validator = function_body(
            cls.mem_source,
            "NV_STATUS\nmemValidateLocalFbWrapperRollbackChecked")
        destruct_source = cls.mem_source[
            cls.mem_source.index("NV_STATUS\nmemDestructCommonWithDeviceChecked") :]
        cls.destruct = function_body(
            destruct_source, "memDestructCommonWithDeviceChecked")

    def test_dispatch_precedes_singleton_reject(self) -> None:
        self.assertLess(self.prepare.index("m->DupCount > 1"),
                        self.prepare.index("VIDMEM_REJECT(9"))

    def test_wrapper_path_does_not_retire_backing(self) -> None:
        for forbidden in (
            "kchannelAdmitVaRetireChecked",
            "memmgrReleaseZbcSurfaceChecked",
            "vidmemPmaFree",
            "memDetachFbMetadataChecked",
        ):
            self.assertNotIn(forbidden, self.helper)

    def test_preflight_is_validation_only(self) -> None:
        for mutation in (
            "btreeUnlink(",
            "memory->RefCount = 0",
            "successor->RefCount = 1",
            "m->DupCount--",
            "memory->bConstructed = NV_FALSE",
            "sunosFbOwnerClient = successorRef",
        ):
            self.assertNotIn(mutation, self.helper)

    def test_detach_mutates_only_after_successful_unlink(self) -> None:
        unlink = self.commit.index("btreeUnlink")
        self.assertLess(self.commit.index("if (!release)"), unlink)
        for mutation in (
            "memory->pHwResource->refCount--",
            "successor->RefCount = memory->RefCount",
            "m->DupCount--",
            "memory->bConstructed = NV_FALSE",
        ):
            self.assertLess(unlink, self.commit.index(mutation))

    def test_unlink_failure_is_returned_before_mutation(self) -> None:
        unlink = self.commit.index("status = btreeUnlink")
        failed = self.commit.index("if (status != NV_OK)", unlink)
        returned = self.commit.index("return status", failed)
        first_mutation = self.commit.index("memory->pHwResource->refCount--")
        self.assertLess(unlink, failed)
        self.assertLess(failed, returned)
        self.assertLess(returned, first_mutation)

    def test_common_destructor_cannot_repeat_special_detach(self) -> None:
        self.assertNotIn("memDetachLocalFbWrapperChecked", self.destruct)
        self.assertIn("return memDetachLocalFbWrapperChecked(memory, NV_FALSE)",
                      self.helper)

    def test_detach_commits_only_after_tls_installation(self) -> None:
        self.assertIn("return memDetachLocalFbWrapperChecked(memory, NV_TRUE)",
                      self.after_tls)
        self.assertIn("memCommitSysmemFreeAfterTlsChecked(pResourceRef)",
                      (ROOT / "src/nvidia/src/libraries/resserv/src/rs_client.c").read_text())

    def test_owner_tuple_and_memory_ref_move_together(self) -> None:
        for statement in (
            "memory->RefCount = 0",
            "successor->RefCount = memory->RefCount",
            "pma->sunosFbOwnerClient = successorRef->pClient->hClient",
            "pma->sunosFbOwnerMemory = successorRef->hResource",
        ):
            self.assertIn(statement, self.commit)

    def test_rpc_and_uncertain_states_remain_excluded(self) -> None:
        self.assertIn("pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_LOCAL", self.helper)
        self.assertIn("wrapper->bRpcAlloc", self.helper)
        self.assertIn("wrapper->bRegisteredWithGsp", self.helper)

    def test_exact_lut_and_registration_rollback_shapes_are_required(self) -> None:
        for predicate in (
            "ref == NULL || ref->pClient == NULL",
            "contextDmaShape = m->DupCount == 2 && m->RefCount == 3",
            "rollbackShape = m->DupCount == 2 && m->RefCount == 2",
            "m->childDescriptorCnt == 0 && pma->refCount == 2",
            "!memory->isMemDescOwner",
            "memdescGetDestroyCallbackList(m) != NULL",
            "osIsRaisedIRQL()",
        ):
            self.assertIn(predicate, self.helper)
        for predicate in (
            "contextDmaShape = m != NULL && pma != NULL",
            "m->DupCount == 2 && m->RefCount == 3",
            "rollbackShape = m != NULL && pma != NULL",
            "m->DupCount == 2 && m->RefCount == 2",
            "m->childDescriptorCnt == 0 && pma->refCount == 2",
            "memdescGetDestroyCallbackList(m) != NULL",
            "osIsRaisedIRQL()",
        ):
            self.assertIn(predicate, self.commit)

    def test_survivor_context_dma_is_reciprocal_and_exact(self) -> None:
        for predicate in (
            "indexRefIter(&successorRef->depRefMap, classId(ContextDma))",
            "contextRef->internalClassId != classId(ContextDma)",
            "indexRefIter(&contextRef->depBackRefMap",
            "*ppMemoryRef != successorRef",
            "contextDma->pMemory != successor",
            "RES_GET_REF(contextDma) != contextRef",
            "contextRef->pParentRef != successorRef->pParentRef",
            "mapFind(&contextRef->pClient->resourceMap",
            "contextDma->pMemDesc->_pParentDescriptor != m",
        ):
            self.assertIn(predicate, self.child_validator)
        self.assertIn(
            "memValidateLocalFbWrapperChildChecked(memory, successor) != NV_OK",
            self.helper)
        self.assertIn(
            "memValidateLocalFbWrapperChildChecked(memory, successor) != NV_OK",
            self.commit)

    def test_registration_failure_rollback_is_nonowner_only_and_unlinked(self) -> None:
        for predicate in (
            "m->DupCount != 2",
            "m->RefCount != 2",
            "m->childDescriptorCnt != 0",
            "memory->isMemDescOwner",
            "!successor->isMemDescOwner",
            "multimapCountItems(&candidate->depRefMap) != 0",
            "multimapCountItems(&candidate->depBackRefMap) != 0",
            "mapCount(&candidate->interMappingContextMap) != 0",
        ):
            self.assertIn(predicate, self.rollback_validator)
        self.assertIn(
            "memValidateLocalFbWrapperRollbackChecked(memory, successor) != NV_OK",
            self.helper)
        self.assertIn(
            "memValidateLocalFbWrapperRollbackChecked(memory, successor) != NV_OK",
            self.commit)

    def test_context_dma_dependency_failure_is_propagated(self) -> None:
        self.assertIn(
            "status = refAddDependant(pMemoryRef, RES_GET_REF(pContextDma))",
            self.context_dma_source)
        self.assertIn(
            "_ctxdmaDestruct(pContextDma, pClient->hClient)",
            self.context_dma_source)
        add_dependant = function_body(
            self.rs_resource_source, "refAddDependant")
        second_add = add_dependant.index(
            "status = indexAdd(&pResourceRef->depRefMap")
        rollback = add_dependant.index(
            "indexRemove(&pDependantRef->depBackRefMap", second_add)
        self.assertLess(second_add, rollback)

    def test_singleton_retry_admits_only_detached_retirement_record(self) -> None:
        retire_lookup = self.prepare.index("record = _vidmemRetireRecord(memory)")
        btree = self.prepare.index("status = btreeSearch", retire_lookup)
        self.assertLess(retire_lookup, btree)
        for predicate in (
            "record != NULL && record->localDetached",
            "memory->bConstructed",
            "m->DupCount != 0",
            "memory->dupListItem.pNext != NULL",
            "record->hadHw && !record->hwDone",
            "!record->localOnly && !record->remoteDone",
        ):
            self.assertIn(predicate, self.prepare)


class LifetimeModel(unittest.TestCase):
    def test_live_nv_kms_sequence(self) -> None:
        group = Group()
        before = copy.deepcopy(group)
        group.release_wrapper(0x1006E, release=False)
        self.assertEqual(group, before)

        group.release_wrapper(0x1006E)
        self.assertEqual((group.descriptor_refs, group.duplicates,
                          group.children, group.pma_refs), (2, 1, 1, 1))
        self.assertEqual(group.pma_owner, 0x1006F)
        self.assertEqual(group.page_frees, 0)
        self.assertTrue(group.wrappers[0].owner)
        self.assertEqual(group.wrappers[0].memory_ref, 1)

        group.destroy_child()
        self.assertEqual((group.descriptor_refs, group.children), (1, 0))
        group.final_release()
        self.assertEqual(group.page_frees, 1)

    def test_nonowner_with_live_context_dma_fails_closed(self) -> None:
        group = Group()
        before = copy.deepcopy(group)
        with self.assertRaises(AssertionError):
            group.release_wrapper(0x1006F)
        self.assertEqual(group, before)

    def test_failed_context_registration_retires_copy_then_original_once(self) -> None:
        group = Group()
        group.fail_context_registration()
        self.assertEqual((group.descriptor_refs, group.duplicates,
                          group.children, group.pma_refs), (2, 2, 0, 2))

        group.release_wrapper(0x1006F)
        self.assertEqual((group.descriptor_refs, group.duplicates,
                          group.children, group.pma_refs), (1, 1, 0, 1))
        self.assertEqual(group.pma_owner, 0x1006E)
        self.assertEqual(group.page_frees, 0)
        self.assertTrue(group.wrappers[0].owner)
        self.assertEqual(group.wrappers[0].handle, 0x1006E)

        group.final_release()
        self.assertEqual(group.page_frees, 1)

    def test_btree_failure_is_atomic_and_retryable(self) -> None:
        group = Group()
        before = copy.deepcopy(group)
        with self.assertRaises(RuntimeError):
            group.release_wrapper(0x1006E, btree_ok=False)
        self.assertEqual(group, before)
        group.release_wrapper(0x1006E)
        self.assertEqual(group.pma_owner, 0x1006F)

    def test_shared_hw_reference_moves_without_release(self) -> None:
        group = Group(hw_refs=2)
        group.release_wrapper(0x1006E)
        self.assertEqual(group.hw_refs, 1)
        self.assertTrue(group.wrappers[0].hw)
        self.assertEqual(group.page_frees, 0)
        group.destroy_child()
        group.final_release()
        self.assertEqual(group.hw_refs, 0)

    def test_fail_closed_shapes(self) -> None:
        mutations = (
            lambda g: setattr(g, "pma_refs", 3),
            lambda g: setattr(g, "remote", "REGISTERED"),
            lambda g: (setattr(g, "descriptor_refs", 2),
                       setattr(g, "children", 0)),
            lambda g: setattr(g, "descriptor_refs", 4),
            lambda g: (setattr(g, "descriptor_refs", 4),
                       setattr(g, "children", 2)),
            lambda g: setattr(g, "hw_refs", 1),
            lambda g: setattr(g.wrappers[1], "registered", True),
            lambda g: setattr(g.wrappers[1], "rpc_alloc", True),
            lambda g: setattr(g, "hw_eligible", False),
            lambda g: setattr(g, "context_forward", False),
            lambda g: setattr(g, "context_back", False),
            lambda g: setattr(g, "context_owner", 0x1006E),
            lambda g: setattr(g, "context_parent", False),
        )
        for mutate in mutations:
            with self.subTest(mutate=mutate):
                group = Group(hw_refs=2) if mutate in (mutations[5], mutations[8]) else Group()
                mutate(group)
                with self.assertRaises(AssertionError):
                    group.release_wrapper(0x1006E)


if __name__ == "__main__":
    unittest.main()
