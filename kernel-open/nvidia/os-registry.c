/*
 * SPDX-FileCopyrightText: Copyright (c) 2000-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#define  __NO_VERSION__
#define NV_DEFINE_REGISTRY_KEY_TABLE
#include "os-interface.h"
#include "nv-linux.h"
#include "nv-reg.h"
#include "nv-gpu-info.h"
#include <linux/firmware.h>

#define NV_BINARY_REGISTRY_FIRMWARE_DIR "nvidia/"
#define NV_REG_STR_RESIZABLE_BAR_TARGET_MB "ResizableBarTargetMB"
#define NV_REG_STR_DYN_BAR1_P2P_ENABLE     "RMDynBar1P2PEnable"
#define NV_REG_STR_RM_FORCE_STATIC_BAR1    "RMForceStaticBar1"
#define NV_REG_STR_RM_DYN_BAR1_DEMAND_WINDOW "RMDynBar1DemandWindow"

/* The global registry string (module parameter, defined in nv.c). */
extern char *NVreg_RegistryDwords;

static NV_STATUS
nv_parse_binary_registry_token(const char *param_name, char *token,
                               char **key_name, char **path)
{
    if ((key_name == NULL) || (path == NULL))
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    // Extract key name before first '='; reject if missing or empty
    if (((*key_name = strsep(&token, "=")) == NULL) || !strlen(*key_name))
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: %s contains malformed token: missing key name\n",
                  param_name);
        return NV_ERR_INVALID_ARGUMENT;
    }

    // Extract file path after first '='; reject if missing or empty
    if (((*path = strsep(&token, "=")) == NULL) || !strlen(*path))
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: %s contains malformed token for key \"%s\": missing path\n",
                  param_name, *key_name);
        return NV_ERR_INVALID_ARGUMENT;
    }

    // Reject tokens with more than one '=' (e.g. "key=path=extra")
    if (strsep(&token, "=") != NULL)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: %s contains malformed token for key \"%s\": too many '=' separators\n",
                  param_name, *key_name);
        return NV_ERR_INVALID_ARGUMENT;
    }

    return NV_OK;
}

static NV_STATUS
nv_write_binary_registry_file(nvidia_stack_t *sp, nv_state_t *nv,
                              const char *key_name, const char *relative_path,
                              const char *param_name)
{
    int fw_status;
    char *firmware_path = NULL;
    NV_STATUS status;
    size_t firmware_path_len;
    const struct firmware *fw = NULL;
    nv_linux_state_t *nvl;

    if ((nv == NULL) || (key_name == NULL) ||
        (relative_path == NULL) || (param_name == NULL))
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    nvl = NV_GET_NVL_FROM_NV_STATE(nv);

    firmware_path_len = strlen(NV_BINARY_REGISTRY_FIRMWARE_DIR) +
                        strlen(relative_path) + 1;

    status = os_alloc_mem((void **)&firmware_path, firmware_path_len);
    if (status != NV_OK)
    {
        return status;
    }

    snprintf(firmware_path, firmware_path_len, "%s%s",
             NV_BINARY_REGISTRY_FIRMWARE_DIR, relative_path);

    fw_status = request_firmware(&fw, firmware_path, nvl->dev);
    if (fw_status != 0)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: %s key \"%s\" failed to load firmware file \"%s\" (rc=%d)\n",
                  param_name, key_name, firmware_path, fw_status);
        status = NV_ERR_OBJECT_NOT_FOUND;
        goto done;
    }

    if (fw->size > NV_U32_MAX)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: %s key \"%s\" firmware file \"%s\" too large (%zu bytes)\n",
                  param_name, key_name, firmware_path, fw->size);
        status = NV_ERR_INVALID_DATA;
        goto done;
    }

    status = rm_write_registry_binary(sp, nv, key_name,
                                      (NvU8 *)fw->data, (NvU32)fw->size);
    if (status != NV_OK)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: %s key \"%s\" failed to write registry binary (status=0x%x)\n",
                  param_name, key_name, status);
    }

done:
    if (fw != NULL)
    {
        release_firmware(fw);
    }

    os_free_mem(firmware_path);
    return status;
}

/*!
 * @brief This function parses the PCI BDF identifier string and returns the
 * Domain, Bus, Device and function components from the PCI BDF string.
 *
 * This parser is highly adaptable and hence allows PCI BDF string in following
 * 3 formats.
 *
 * 1)  bus:slot                 : Domain and function defaults to 0.
 * 2)  domain:bus:slot          : Function defaults to 0.
 * 3)  domain:bus:slot.func     : Complete PCI dev id string.
 *
 * @param[in]  pci_dev_str      String containing the BDF to be parsed.
 * @param[out] pci_domain       Pointer where pci_domain is to be returned.
 * @param[out] pci_bus          Pointer where pci_bus is to be returned.
 * @param[out] pci_slot         Pointer where pci_slot is to be returned.
 * @param[out] pci_func         Pointer where pci_func is to be returned.
 *
 * @return NV_TRUE if succeeds, or NV_FALSE otherwise.
 */
static NV_STATUS pci_str_to_bdf(char *pci_dev_str, NvU32 *pci_domain,
    NvU32 *pci_bus, NvU32 *pci_slot, NvU32 *pci_func)
{
    char *option_string = NULL;
    char *token, *string;
    NvU32 domain, bus, slot;
    NV_STATUS status = NV_OK;

    //
    // remove_spaces() allocates memory, hence we need to keep a pointer
    // to the original string for freeing at end of function.
    //
    if ((option_string = rm_remove_spaces(pci_dev_str)) == NULL)
    {
        // memory allocation failed, returning
        return NV_ERR_GENERIC;
    }

    string = option_string;

    if (!strlen(string) || !pci_domain || !pci_bus || !pci_slot || !pci_func)
    {
        status = NV_ERR_INVALID_ARGUMENT;
        goto done;
    }

    if ((token = strsep(&string, ".")) != NULL)
    {
        // PCI device can have maximum 8 functions only.
        if ((string != NULL) && (!(*string >= '0' && *string <= '7') ||
            (strlen(string) > 1)))
        {
            nv_printf(NV_DBG_ERRORS,
                      "NVRM: Invalid PCI function in token %s\n",
                      pci_dev_str);
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }
        else if (string == NULL)
        {
            *pci_func = 0;
        }
        else
        {
            *pci_func = (NvU32)(*string - '0');
        }

        domain = simple_strtoul(token, &string, 16);

        if ((string == NULL) || (*string != ':') || (*(string + 1) == '\0'))
        {
            nv_printf(NV_DBG_ERRORS,
                      "NVRM: Invalid PCI domain/bus in token %s\n",
                      pci_dev_str);
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }

        token = string;
        bus = simple_strtoul((token + 1), &string, 16);

        if (string == NULL)
        {
            nv_printf(NV_DBG_ERRORS,
                      "NVRM: Invalid PCI bus/slot in token %s\n",
                      pci_dev_str);
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }

        if (*string != '\0')
        {
            if ((*string != ':') || (*(string + 1) == '\0'))
            {
                nv_printf(NV_DBG_ERRORS,
                          "NVRM: Invalid PCI slot in token %s\n",
                          pci_dev_str);
                status = NV_ERR_INVALID_ARGUMENT;
                goto done;
            }

            token = string;
            slot = (NvU32)simple_strtoul(token + 1, &string, 16);
            if ((slot == 0) && ((token + 1) == string))
            {
                nv_printf(NV_DBG_ERRORS,
                          "NVRM: Invalid PCI slot in token %s\n",
                          pci_dev_str);
                status = NV_ERR_INVALID_ARGUMENT;
                goto done;
            }
            *pci_domain = domain;
            *pci_bus = bus;
            *pci_slot = slot;
        }
        else
        {
            *pci_slot = bus;
            *pci_bus = domain;
            *pci_domain = 0;
        }
        status = NV_OK;
    }
    else
    {
        status = NV_ERR_INVALID_ARGUMENT;
    }

done:
    // Freeing the memory allocated by remove_spaces().
    os_free_mem(option_string);
    return status;
}

/*
 * Read the planner-supplied VRAM target for an early PCI probe.  This is an
 * OS-only key in NVreg_RegistryDwordsPerDevice; it is not an RM registry key
 * and must not be confused with OverrideFbSize (which changes usable VRAM).
 * The target is the runtime FB size in MiB.  The early ReBAR code selects the
 * largest supported size not exceeding min(target, NVreg_ResizableBarMaxMB).
 *
 * A target is useful only for an explicitly armed dynamic route.  Require
 * RMDynBar1P2PEnable=1 and RMForceStaticBar1=0 in the same matching pci=
 * scope as the target.  This keeps the no-key clamp/static path and explicit
 * off/fallback configurations from being resized by a planner manifest.
 *
 * Return NV_ERR_INVALID_ARGUMENT for a malformed, duplicate, unmatched, or
 * incomplete target scope so the caller leaves BAR1 unchanged instead of
 * falling back to an unconstrained largest-supported-size resize.
 *
 * M15 #4: when no per-device block carries a target for this GPU, the
 * GLOBAL carrier is consulted: ResizableBarTargetMB inside
 * NVreg_RegistryDwords states the human's number once for every NVIDIA
 * display-class GPU, so the manifest never has to type PCI addresses
 * (which go stale silently on a card move).  A scope typed off
 * (RMDynBar1P2PEnable=0) or typed static (RMForceStaticBar1!=0) vetoes
 * the global number for that GPU: explicit intent outranks a
 * platform-wide statement.
 */
/*
 * M15 #4: the global target carrier itself.  Same fail-closed doctrine
 * as the per-device path: a malformed or duplicated global key returns
 * NV_ERR_INVALID_ARGUMENT so the caller leaves BAR1 exactly as firmware
 * left it; absence returns success with *found unset.  Eligibility is
 * the M15 #2 discovery surface: NVIDIA-owned, display base class.
 */
static NV_STATUS nv_get_global_resizable_bar_target_mb(struct pci_dev *pci_dev,
                                                       NvU32 *target_mb,
                                                       NvBool *found)
{
    NV_STATUS status = NV_OK;
    char *option_string, *ptr, *entry, *name, *value;
    NvU32 value32;

    if ((pci_dev->vendor != PCI_VENDOR_ID_NVIDIA) ||
        ((pci_dev->class >> 16) != PCI_BASE_CLASS_DISPLAY))
        return NV_OK;

    if (NVreg_RegistryDwords == NULL)
        return NV_OK;

    option_string = rm_remove_spaces(NVreg_RegistryDwords);
    if (option_string == NULL)
        return NV_ERR_NO_MEMORY;

    ptr = option_string;
    while ((entry = strsep(&ptr, ";")) != NULL)
    {
        if (!strlen(entry))
            continue;

        name = strsep(&entry, "=");
        value = strsep(&entry, "=");
        if ((name == NULL) || !strlen(name) || (value == NULL) ||
            !strlen(value) || (strsep(&entry, "=") != NULL))
            continue;   /* other keys are RM's territory, not ours to police */

        if (strcmp(name, NV_REG_STR_RESIZABLE_BAR_TARGET_MB) != 0)
            continue;

        if (*found || (kstrtou32(value, 0, &value32) != 0) ||
            (value32 == 0))
        {
            status = NV_ERR_INVALID_ARGUMENT;
            break;
        }

        *target_mb = value32;
        *found = NV_TRUE;
    }

    if ((status == NV_OK) && *found)
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s using global ResizableBarTargetMB %u MiB (no per-device target)\n",
            pci_name(pci_dev), *target_mb);
    }

    os_free_mem(option_string);
    return status;
}

NV_STATUS nv_get_resizable_bar_target_mb(struct pci_dev *pci_dev,
                                          NvU32 *target_mb,
                                          NvBool *found)
{
    NV_STATUS status = NV_OK;
    char *option_string = NULL;
    char *ptr, *entry, *name, *value;
    NvBool in_scope = NV_FALSE;
    NvBool scope_match = NV_FALSE;
    NvBool scope_target = NV_FALSE;
    NvBool scope_dyn_present = NV_FALSE;
    NvBool scope_dyn_enabled = NV_FALSE;
    NvBool scope_static_present = NV_FALSE;
    NvBool scope_static_dynamic = NV_FALSE;
    NvBool typed_off = NV_FALSE;
    NvBool typed_static_forced = NV_FALSE;
    NvBool any_policy = NV_FALSE;
    NvU32 scope_target_mb = 0;
    NvU32 selected_target_mb = 0;
    NvU32 matching_scope_count = 0;
    NvU32 matching_target_count = 0;
    NvU32 matching_complete_count = 0;
    NvU32 domain, bus, slot, func;
    NvU32 value32;

    if ((pci_dev == NULL) || (target_mb == NULL) || (found == NULL))
        return NV_ERR_INVALID_ARGUMENT;

    *found = NV_FALSE;
    *target_mb = 0;

    if (NVreg_RegistryDwordsPerDevice == NULL)
        return nv_get_global_resizable_bar_target_mb(pci_dev, target_mb,
                                                     found);

    option_string = rm_remove_spaces(NVreg_RegistryDwordsPerDevice);
    if (option_string == NULL)
        return NV_ERR_NO_MEMORY;

    ptr = option_string;
    while ((entry = strsep(&ptr, ";")) != NULL)
    {
        if (!strlen(entry))
            continue;

        name = strsep(&entry, "=");
        value = strsep(&entry, "=");
        if ((name == NULL) || !strlen(name) || (value == NULL) ||
            !strlen(value) || (strsep(&entry, "=") != NULL))
        {
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }

        if (strcmp(name, NV_REG_PCI_DEVICE_BDF) == 0)
        {
            // Finish the preceding scope before starting a new one.  Policy
            // keys must be validated in the same scope as the target.
            if (in_scope && scope_match)
            {
                matching_scope_count++;
                if (scope_dyn_present && !scope_dyn_enabled)
                    typed_off = NV_TRUE;
                if (scope_static_present && !scope_static_dynamic)
                    typed_static_forced = NV_TRUE;
                if (scope_target)
                {
                    matching_target_count++;
                    selected_target_mb = scope_target_mb;
                }
                if (scope_target && scope_dyn_present && scope_dyn_enabled &&
                    scope_static_present && scope_static_dynamic)
                {
                    matching_complete_count++;
                }
            }

            status = pci_str_to_bdf(value, &domain, &bus, &slot, &func);
            if (status != NV_OK)
                goto done;

            in_scope = NV_TRUE;
            scope_match = (domain == NV_PCI_DOMAIN_NUMBER(pci_dev)) &&
                          (bus == NV_PCI_BUS_NUMBER(pci_dev)) &&
                          (slot == NV_PCI_SLOT_NUMBER(pci_dev)) &&
                          (func == PCI_FUNC(pci_dev->devfn));
            scope_target = NV_FALSE;
            scope_target_mb = 0;
            scope_dyn_present = NV_FALSE;
            scope_dyn_enabled = NV_FALSE;
            scope_static_present = NV_FALSE;
            scope_static_dynamic = NV_FALSE;
            continue;
        }

        // The native per-device parser ignores entries before the first pci=
        // scope.  Target/dynamic keys there are ambiguous, so fail closed.
        if (!in_scope)
        {
            if ((strcmp(name, NV_REG_STR_RESIZABLE_BAR_TARGET_MB) == 0) ||
                (strcmp(name, NV_REG_STR_DYN_BAR1_P2P_ENABLE) == 0) ||
                (strcmp(name, NV_REG_STR_RM_FORCE_STATIC_BAR1) == 0))
            {
                status = NV_ERR_INVALID_ARGUMENT;
                goto done;
            }
            continue;
        }

        if (strcmp(name, NV_REG_STR_RESIZABLE_BAR_TARGET_MB) == 0)
        {
            // Duplicate keys are ambiguous even in a scope for another BDF.
            if (scope_target || (kstrtou32(value, 0, &value32) != 0) ||
                (value32 == 0))
            {
                status = NV_ERR_INVALID_ARGUMENT;
                goto done;
            }
            scope_target = NV_TRUE;
            scope_target_mb = value32;
            any_policy = NV_TRUE;
            continue;
        }

        if (strcmp(name, NV_REG_STR_DYN_BAR1_P2P_ENABLE) == 0)
        {
            if (scope_dyn_present || (kstrtou32(value, 0, &value32) != 0) ||
                (value32 > 1))
            {
                status = NV_ERR_INVALID_ARGUMENT;
                goto done;
            }
            scope_dyn_present = NV_TRUE;
            scope_dyn_enabled = (value32 == 1);
            any_policy = NV_TRUE;
            continue;
        }

        if (strcmp(name, NV_REG_STR_RM_FORCE_STATIC_BAR1) == 0)
        {
            if (scope_static_present || (kstrtou32(value, 0, &value32) != 0) ||
                (value32 > 2))
            {
                status = NV_ERR_INVALID_ARGUMENT;
                goto done;
            }
            scope_static_present = NV_TRUE;
            scope_static_dynamic = (value32 == 0);
            any_policy = NV_TRUE;
            continue;
        }
    }

    // Account for the final scope.
    if (in_scope && scope_match)
    {
        matching_scope_count++;
        if (scope_dyn_present && !scope_dyn_enabled)
            typed_off = NV_TRUE;
        if (scope_static_present && !scope_static_dynamic)
            typed_static_forced = NV_TRUE;
        if (scope_target)
        {
            matching_target_count++;
            selected_target_mb = scope_target_mb;
        }
        if (scope_target && scope_dyn_present && scope_dyn_enabled &&
            scope_static_present && scope_static_dynamic)
        {
            matching_complete_count++;
        }
    }

    // Never fall back to an unconstrained largest-supported-size resize when
    // any target/dynamic policy was supplied.  Repeated matching scopes and
    // duplicate targets are ambiguous and must leave BAR1 unchanged.
    if (((matching_scope_count > 1) && any_policy) ||
        (matching_target_count > 1))
    {
        status = NV_ERR_INVALID_ARGUMENT;
        goto done;
    }

    if (matching_target_count == 1)
    {
        // The target, dynamic opt-in, and static-mode override must all be in
        // the one matching scope, with the exact dynamic values.
        if (matching_complete_count != 1)
        {
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }
        *target_mb = selected_target_mb;
        *found = NV_TRUE;
    }
    else if (typed_off || typed_static_forced)
    {
        // This GPU was explicitly typed off or typed static: the global
        // number must not resize it.  The legacy doctrine stands: policy
        // stated anywhere without a complete matching scope is ambiguous
        // and fails closed.
        if (any_policy)
        {
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }
    }
    else
    {
        // M15 #4: no per-device target for this GPU - consult the global
        // carrier.  A malformed global key returns non-OK (BAR1 left
        // unchanged); an absent global key restores the legacy
        // any_policy doctrine verbatim.
        status = nv_get_global_resizable_bar_target_mb(pci_dev, target_mb,
                                                       found);
        if ((status == NV_OK) && !*found && any_policy)
        {
            // This includes a target for another BDF and dynamic policy
            // without a target.  Returning success here would permit an
            // unsafe resize.
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }
    }

done:
    if (status != NV_OK)
    {
        *found = NV_FALSE;
        *target_mb = 0;
    }
    os_free_mem(option_string);
    return status;
}

/*!
 * @brief This function checks NVreg_CoherentGPUMemoryMode on GPU initialization
 * to set the right defaults, which can be platform specific and implied. Previously
 * the default was CDMM is an opt-in. The new logic is called on GPU initialization
 * and if the user has not provided a preference, CDMM mode is enabled.
 *
 * @param[in] sp        Pointer to nvidia_stack_t
 */
void nv_enable_cdmm_mode(nvidia_stack_t *sp)
{
    // The user has made a preference, just return
    if (NVreg_CoherentGPUMemoryMode != NULL)
    {
        return;
    }

    NVreg_EnableNUMA = 0;
    rm_write_registry_dword(sp, NULL, NV_REG_ENABLE_NUMA,
                            NVreg_EnableNUMA);
    return;
}

/*!
 * @brief Parse and apply per-device binary registry key files configured via
 * NVreg_RegistryBinaryFilePerDevice.
 *
 * @param[in]  sp          pointer to nvidia_stack_t struct.
 * @param[in]  current_nv  pointer to the currently probing GPU state.
 *
 * @return NV_OK if succeeds, or NV_STATUS error code otherwise.
 */
NV_STATUS nv_parse_per_device_binary_option_string(nvidia_stack_t *sp,
                                                   nv_state_t *current_nv)
{
    NV_STATUS status = NV_OK;
    char *option_string = NULL;
    char *ptr, *token;
    char *name, *value;
    NvU32 domain, bus, slot, func;
    nv_state_t *nv = NULL;

    if (current_nv == NULL)
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    if (NVreg_RegistryBinaryFilePerDevice == NULL)
    {
        return NV_OK;
    }

    option_string = rm_remove_spaces(NVreg_RegistryBinaryFilePerDevice);
    if (option_string == NULL)
    {
        return NV_ERR_GENERIC;
    }

    ptr = option_string;

    while ((token = strsep(&ptr, ";")) != NULL)
    {
        if (!strlen(token))
        {
            continue;
        }

        status = nv_parse_binary_registry_token("NVreg_RegistryBinaryFilePerDevice",
                                                token, &name, &value);
        if (status != NV_OK)
        {
            break;
        }

        if (strcmp(name, NV_REG_PCI_DEVICE_BDF) == 0)
        {
            status = pci_str_to_bdf(value, &domain, &bus, &slot, &func);

            if (status != NV_OK)
            {
                nv = NULL;
                status = NV_OK;
                continue;
            }

            if ((current_nv->pci_info.domain == domain) &&
                (current_nv->pci_info.bus == bus) &&
                (current_nv->pci_info.slot == slot) &&
                (current_nv->pci_info.function == func))
            {
                nv = current_nv;
            }
            else
            {
                nv = NULL;
            }
            continue;
        }

        if (nv == NULL)
        {
            continue;
        }

        status = nv_write_binary_registry_file(sp, nv, name,
                                               value, "NVreg_RegistryBinaryFilePerDevice");
        if (status != NV_OK)
        {
            break;
        }
    }

    os_free_mem(option_string);
    return status;
}

/*
 * M15 #2: discovery over typing.  A GPU is an auto-arm candidate for the
 * dynamic BAR1 P2P route when the platform itself says so: NVIDIA-owned
 * function in the display base class.  The 3D-vs-VGA subclass split is
 * NOT usable here - professional NVIDIA cards (RTX 4000 Ada, RTX PRO
 * Blackwell) enumerate as 0x0300 VGA-compatible - so the predicate is
 * the base class and the fail-closed weight is carried by what follows:
 * RM's own qualification gates (route support, BAR1 qualification,
 * ReBAR) still decide the route, per-device typed keys still override
 * (an explicit RMDynBar1P2PEnable=0 is a typed veto and always wins),
 * and a device we cannot enumerate live is never armed.
 */
static bool nv_dynbar1_auto_arm_eligible(const nv_state_t *nv)
{
    struct pci_dev *pdev;
    bool ok;

    pdev = pci_get_domain_bus_and_slot(nv->pci_info.domain, nv->pci_info.bus,
                                       PCI_DEVFN(nv->pci_info.slot,
                                                 nv->pci_info.function));
    if (pdev == NULL)
        return false;   /* no live truth about this device: don't arm */
    ok = (pdev->vendor == PCI_VENDOR_ID_NVIDIA) &&
         ((pdev->class >> 16) == PCI_BASE_CLASS_DISPLAY);
    pci_dev_put(pdev);
    return ok;
}

/*!
 * @brief This function parses the registry keys per GPU device. It accepts a
 * semicolon separated list of key=value pairs. The first key value pair MUST be
 * "pci=DDDD:BB:DD.F;" where DDDD is Domain, BB is Bus Id, DD is device slot
 * number and F is the Function. This PCI BDF is used to identify which GPU to
 * assign the registry keys that follows next.
 * If a GPU corresponding to the value specified in "pci=DDDD:BB:DD.F;" is NOT
 * found, then all the registry keys that follows are skipped, until we find next
 * valid pci identified "pci=DDDD:BB:DD.F;". Following are the valid formats for
 * the value of the "pci" string:
 * 1)  bus:slot                 : Domain and function defaults to 0.
 * 2)  domain:bus:slot          : Function defaults to 0.
 * 3)  domain:bus:slot.func     : Complete PCI dev id string.
 *
 *
 * @param[in]  sp          pointer to nvidia_stack_t struct.
 * @param[in]  current_nv  pointer to the currently probing GPU state.
 *
 * @return NV_OK if succeeds, or NV_STATUS error code otherwise.
 */
NV_STATUS nv_parse_per_device_option_string(nvidia_stack_t *sp,
                                            nv_state_t *current_nv)
{
    NV_STATUS status = NV_OK;
    char *option_string = NULL;
    char *ptr, *token;
    char *name, *value;
    NvU32 data, domain, bus, slot, func;
    NvBool typed_p2p_enable = NV_FALSE;
    NvBool typed_static_forced = NV_FALSE;
    nv_state_t *nv = NULL;

    if (current_nv == NULL)
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    if (NVreg_RegistryDwordsPerDevice != NULL)
    {
        if ((option_string = rm_remove_spaces(NVreg_RegistryDwordsPerDevice)) == NULL)
        {
            return NV_ERR_GENERIC;
        }

        ptr = option_string;

        while ((token = strsep(&ptr, ";")) != NULL)
        {
            if (!(name = strsep(&token, "=")) || !strlen(name))
            {
                continue;
            }

            if (!(value = strsep(&token, "=")) || !strlen(value))
            {
                continue;
            }

            if (strsep(&token, "=") != NULL)
            {
                continue;
            }

            // If this key is "pci", then value is pci_dev id string
            // which needs special parsing as it is NOT a dword.
            if (strcmp(name, NV_REG_PCI_DEVICE_BDF) == 0)
            {
                status = pci_str_to_bdf(value, &domain, &bus, &slot, &func);

                // Check if PCI_DEV id string was in a valid format or NOT.
                if (NV_OK != status)
                {
                    // lets reset cached pci dev
                    nv = NULL;
                }
                else if ((current_nv->pci_info.domain == domain) &&
                         (current_nv->pci_info.bus == bus) &&
                         (current_nv->pci_info.slot == slot) &&
                         (current_nv->pci_info.function == func))
                {
                    nv = current_nv;
                }
                else
                {
                    //
                    // BDF doesn't match the currently probing GPU;
                    // skip registry keys until next matching
                    // pci= entry.
                    //
                    nv = NULL;
                }
                continue;
            }

            //
            // Check if cached pci_dev string in the commandline is in valid
            // format, else we will skip all the successive registry entries
            // (<key, value> pairs) until a valid PCI_DEV string is encountered
            // in the commandline.
            //
            if (!nv)
                continue;

            // This key is consumed only by the early PCI ReBAR probe.  It is
            // deliberately not an RM registry key (OverrideFbSize is different).
            if (strcmp(name, NV_REG_STR_RESIZABLE_BAR_TARGET_MB) == 0)
                continue;

            // M15 #2: remember that THIS GPU was spoken to about dynamic
            // BAR1 P2P, whatever value was typed.  A typed value (even 0)
            // is a human decision and disables auto-arming for it.
            if (strcmp(name, NV_REG_STR_DYN_BAR1_P2P_ENABLE) == 0)
                typed_p2p_enable = NV_TRUE;

            // M15 #2b: a typed RMForceStaticBar1!=0 is explicit static-
            // route intent for this GPU; synthesis must not clobber it.
            if ((strcmp(name, NV_REG_STR_RM_FORCE_STATIC_BAR1) == 0) &&
                ((NvU32)simple_strtoul(value, NULL, 0) != 0))
                typed_static_forced = NV_TRUE;

            data = (NvU32)simple_strtoul(value, NULL, 0);

            rm_write_registry_dword(sp, nv, name, data);
        }

        os_free_mem(option_string);
    }

    /*
     * M15 #2: no typed RMDynBar1P2PEnable for this GPU means the operator
     * never spoke about it, not that they vetoed it: arm by discovery
     * what the platform itself states - NVIDIA-owned display-class
     * function - with the same three keys this box's manifest has always
     * typed.  RMDynBar1WindowMaxMB is deliberately NOT synthesized: its
     * M13 semantics (absent = derived AUTO) are the discovery-correct
     * choice.  Partial typed blocks do not suppress auto-arming; only an
     * explicitly typed RMDynBar1P2PEnable (any value) does.  RM's own
     * qualification gates still hold the route: auto-arming merely
     * replaces typing with predicates.  A parse error in the typed
     * string suppresses synthesis: a manifest we could not read
     * confidently is exactly when we must not guess.
     */
    if (!typed_p2p_enable && !typed_static_forced && (status == NV_OK) &&
        nv_dynbar1_auto_arm_eligible(current_nv))
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: %04x:%02x:%02x.%x: dynbar1 P2P AUTO-ARMED by discovery (NVIDIA display class; RM qualification still applies)\n",
            current_nv->pci_info.domain, current_nv->pci_info.bus,
            current_nv->pci_info.slot, current_nv->pci_info.function);
        rm_write_registry_dword(sp, current_nv,
                                NV_REG_STR_DYN_BAR1_P2P_ENABLE, 1);
        rm_write_registry_dword(sp, current_nv,
                                NV_REG_STR_RM_FORCE_STATIC_BAR1, 0);
        rm_write_registry_dword(sp, current_nv,
                                NV_REG_STR_RM_DYN_BAR1_DEMAND_WINDOW, 1);
    }

    return status;
}

/*
 * Compare given string UUID with the GpuBlacklist or ExcludedGpus registry
 * parameter string and return whether the UUID is in the GPU exclusion list
 */
NvBool nv_is_uuid_in_gpu_exclusion_list(const char *uuid)
{
    const char *input;
    char *list;
    char *ptr;
    char *token;

    //
    // When both NVreg_GpuBlacklist and NVreg_ExcludedGpus are defined
    // NVreg_ExcludedGpus takes precedence.
    //
    if (NVreg_ExcludedGpus != NULL)
        input = NVreg_ExcludedGpus;
    else if (NVreg_GpuBlacklist != NULL)
        input = NVreg_GpuBlacklist;
    else
        return NV_FALSE;

    if ((list = rm_remove_spaces(input)) == NULL)
        return NV_FALSE;

    ptr = list;

    while ((token = strsep(&ptr, ",")) != NULL)
    {
        if (strcmp(token, uuid) == 0)
        {
            os_free_mem(list);
            return NV_TRUE;
        }
    }
    os_free_mem(list);
    return NV_FALSE;
}

NV_STATUS NV_API_CALL os_registry_init(void)
{
    nv_parm_t *entry;
    unsigned int i;
    nvidia_stack_t *sp = NULL;

    if (nv_kmem_cache_alloc_stack(&sp) != 0)
    {
        return NV_ERR_NO_MEMORY;
    }

    if (NVreg_RmNvlinkBandwidth != NULL)
    {
        rm_write_registry_string(sp, NULL,
                                 "RmNvlinkBandwidth",
                                 NVreg_RmNvlinkBandwidth,
                                 strlen(NVreg_RmNvlinkBandwidth));
    }

    if (NVreg_RmMsg != NULL)
    {
        rm_write_registry_string(sp, NULL,
                "RmMsg", NVreg_RmMsg, strlen(NVreg_RmMsg));
    }

    //
    // CoherentGPUMemoryMode=driver just implies the older 
    // EnableNUMA=0 option (formerly EnableUserNUMAManagement)
    //
    if (NVreg_CoherentGPUMemoryMode != NULL)
    {
        if (strcmp(NVreg_CoherentGPUMemoryMode, "driver") == 0)
        {
            NVreg_EnableNUMA = 0;
        }
        else
        {
            NVreg_EnableNUMA = 1;
        }
    }

    rm_parse_option_string(sp, NVreg_RegistryDwords);

    for (i = 0; (entry = &nv_parms[i])->name != NULL; i++)
    {
        rm_write_registry_dword(sp, NULL, entry->name, *entry->data);
    }

    nv_kmem_cache_free_stack(sp);

    return NV_OK;
}
