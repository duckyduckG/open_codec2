/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Expose the registered codecs and create their components and parameter interfaces.

#include <C2Component.h>
#include <util/C2InterfaceHelper.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "OpenC2Debug.h"

namespace openc2 {

class OpenC2Store : public C2ComponentStore {
public:
    static std::shared_ptr<C2ComponentStore> Create();

    OpenC2Store();
    ~OpenC2Store() override = default;

    C2String getName() const override { return "default"; }

    c2_status_t createComponent(
            C2String name,
            std::shared_ptr<C2Component>* const component) override;

    c2_status_t createInterface(
            C2String name,
            std::shared_ptr<C2ComponentInterface>* const interface) override;

    std::vector<std::shared_ptr<const C2Component::Traits>> listComponents() override;

    c2_status_t copyBuffer(
            std::shared_ptr<C2GraphicBuffer> src,
            std::shared_ptr<C2GraphicBuffer> dst) override;

    c2_status_t query_sm(
            const std::vector<C2Param*>& stackParams,
            const std::vector<C2Param::Index>& heapParamIndices,
            std::vector<std::unique_ptr<C2Param>>* const heapParams) const override;

    c2_status_t config_sm(
            const std::vector<C2Param*>& params,
            std::vector<std::unique_ptr<C2SettingResult>>* const failures) override;

    std::shared_ptr<C2ParamReflector> getParamReflector() const override;

    c2_status_t querySupportedParams_nb(
            std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const override;

    c2_status_t querySupportedValues_sm(
            std::vector<C2FieldSupportedValuesQuery>& fields) const override;

private:
    class StoreIntf;

    std::shared_ptr<C2ReflectorHelper> mReflector;
    std::shared_ptr<StoreIntf> mStoreIntf;
    std::vector<std::shared_ptr<const C2Component::Traits>> mTraits;
    std::atomic<c2_node_id_t> mNextNodeId {1};
};

}  // namespace openc2
