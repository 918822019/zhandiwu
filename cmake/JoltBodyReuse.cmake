# Jolt 5.2's synchronous BodyInterface::AddBody uses the batch entry points.
# Keep singleton prepare/finalize stack-only and reuse vacant leaves before growing the tree.
# Apply to build-directory sources so local, vendored and fetched dependencies stay untouched.
# 物理引擎用空间树缩小碰撞查询范围。这里在配置阶段生成两个修改后的源文件，让单物体加入时少申请内存，并复用树中空位。
# 只替换参与当前构建的源文件路径，保留原依赖目录里的文件。
function(sim_enable_jolt_body_reuse)
    get_target_property(jolt_sources Jolt SOURCES)
    set(updated_sources)
    set(patched_count 0)
    foreach(source IN LISTS jolt_sources)
        if(NOT source MATCHES "/(BroadPhaseQuadTree|QuadTree)\\.cpp$")
            list(APPEND updated_sources "${source}")
            continue()
        endif()
        get_filename_component(name "${source}" NAME)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
        file(READ "${source}" content)
        string(REPLACE "\r\n" "\n" content "${content}")
        if(name STREQUAL "BroadPhaseQuadTree.cpp")
            set(prepare_marker "LayerState *state = new LayerState [mNumLayers];")
            set(prepare [=[
// The one-body path can prepare and finalize in the same stack frame.
	if (inNumber == 1)
		return nullptr;

	LayerState *state = new LayerState [mNumLayers];
]=])
            set(finalize_marker "BodyVector &bodies = mBodyManager->GetBodies();\n\tJPH_ASSERT(mMaxBodies == mBodyManager->GetMaxBodies());\n\n\tLayerState *state = (LayerState *)inAddState;")
            set(finalize [=[
BodyVector &bodies = mBodyManager->GetBodies();
	JPH_ASSERT(mMaxBodies == mBodyManager->GetMaxBodies());

	if (inAddState == nullptr)
	{
		JPH_ASSERT(inNumber == 1);
		Body &body = *bodies[ioBodies->GetIndex()];
		JPH_ASSERT(body.GetID() == *ioBodies && !body.IsInBroadPhase());
		const auto layer = (BroadPhaseLayer::Type)body.GetBroadPhaseLayer();
		auto &tracking = mTracking[ioBodies->GetIndex()];
		JPH_ASSERT(tracking.mBroadPhaseLayer == (BroadPhaseLayer::Type)cBroadPhaseLayerInvalid);
		JPH_ASSERT(tracking.mObjectLayer == cObjectLayerInvalid);
		QuadTree::AddState state;
		mLayers[layer].AddBodiesPrepare(bodies, mTracking, ioBodies, 1, state);
		tracking.mBroadPhaseLayer = layer;
		tracking.mObjectLayer = body.GetObjectLayer();
		mLayers[layer].AddBodiesFinalize(mTracking, 1, state);
		body.SetInBroadPhaseInternal(true);
		return;
	}

	LayerState *state = (LayerState *)inAddState;
]=])
            set(abort_marker "void BroadPhaseQuadTree::AddBodiesAbort(BodyID *ioBodies, int inNumber, AddState inAddState)\n{")
            set(abort [=[
void BroadPhaseQuadTree::AddBodiesAbort(BodyID *ioBodies, int inNumber, AddState inAddState)
{
	if (inAddState == nullptr)
		return; // Nothing was prepared for a singleton.
]=])
            # 这些标记是预期 Jolt 版本的原文。若上游实现或格式变化，就在配置阶段报错，避免只套用一半补丁却继续编译。
            foreach(marker IN ITEMS prepare finalize abort)
                string(FIND "${content}" "${${marker}_marker}" found)
                if(found EQUAL -1)
                    message(FATAL_ERROR "Jolt singleton broad phase hook missing in ${name} (${marker})")
                endif()
                string(REPLACE "${${marker}_marker}" "${${marker}}" content "${content}")
            endforeach()
        else()
            set(marker "// Check if we can create a new root\n\t\tif (TryCreateNewRoot")
            set(reuse [=[
// A removed body leaves a vacant child. Reuse it before growing the tree.
		// The root was already checked. Track only internal nodes in the traversal.
		if (inNumberBodies == 1)
		{
			uint32 nodes[cStackSize];
			uint32 count = 1;
			nodes[0] = root_node.mIndex;
			while (count != 0)
			{
				const uint32 node_index = nodes[--count];
				if (node_index != root_node.mIndex &&
					TryInsertLeaf(ioTracking, node_index, inState.mLeafID, inState.mLeafBounds, inNumberBodies))
					return;
				for (const NodeID child : mAllocator->Get(node_index).mChildNodeID)
					if (child.IsValid() && child.IsNode())
					{
						JPH_ASSERT(count < cStackSize);
						nodes[count++] = child.GetNodeIndex();
					}
			}
		}

		// Check if we can create a new root
		if (TryCreateNewRoot]=])
            string(FIND "${content}" "${marker}" found)
            if(found EQUAL -1)
                message(FATAL_ERROR "Jolt leaf reuse hook missing in ${name}")
            endif()
            string(REPLACE "${marker}" "${reuse}" content "${content}")
        endif()
        # 把替换后的完整 .cpp 写到构建目录，并用新路径替代 Jolt 目标列表里的原路径。最后核对替换数量，两个预期文件都命中才继续。
        set(overlay "${CMAKE_CURRENT_BINARY_DIR}/jolt-body-reuse/${name}")
        file(CONFIGURE OUTPUT "${overlay}" CONTENT "${content}" @ONLY NEWLINE_STYLE LF)
        list(APPEND updated_sources "${overlay}")
        math(EXPR patched_count "${patched_count} + 1")
    endforeach()
    if(NOT patched_count EQUAL 2)
        message(FATAL_ERROR "Expected two Jolt 5.2 broad phase source files, found ${patched_count}")
    endif()
    set_property(TARGET Jolt PROPERTY SOURCES "${updated_sources}")
endfunction()
