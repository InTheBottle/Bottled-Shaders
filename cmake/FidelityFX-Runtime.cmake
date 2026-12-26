# AMD's signed runtime upscaler for D3D12, pinned to a commit of the FidelityFX SDK. Sets CS_FSR4_RUNTIME_DLLS.
set(_fsr4_url
    "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/60f4ea81909200d8542eca14dccb2628b763a9a3/Kits/FidelityFX/signedbin"
)
set(_fsr4_dir "${CMAKE_BINARY_DIR}/_deps/fsr4-runtime")
set(CS_FSR4_RUNTIME_DLLS)
foreach(
    _fsr4_entry
    IN
    ITEMS
        "amd_fidelityfx_loader_dx12.dll=e2d85aa05a9bd9ed8b38935fdf5199372cca6f74c12015143bb6f945ee1608aa"
        "amd_fidelityfx_upscaler_dx12.dll=d0dcccc74a43c44ba435b7a369b456e0970d8a4464e4bd683119b374f2c9fb46"
)
    string(REPLACE "=" ";" _fsr4_entry "${_fsr4_entry}")
    list(GET _fsr4_entry 0 _fsr4_name)
    list(GET _fsr4_entry 1 _fsr4_sha256)
    set(_fsr4_file "${_fsr4_dir}/${_fsr4_name}")
    set(_fsr4_actual "")
    if(EXISTS "${_fsr4_file}")
        file(SHA256 "${_fsr4_file}" _fsr4_actual)
    endif()
    if(NOT _fsr4_actual STREQUAL _fsr4_sha256)
        file(
            DOWNLOAD "${_fsr4_url}/${_fsr4_name}" "${_fsr4_file}"
            STATUS _fsr4_status
            TLS_VERIFY ON
            TIMEOUT 900
            INACTIVITY_TIMEOUT 60
        )
        list(GET _fsr4_status 0 _fsr4_code)
        if(NOT _fsr4_code EQUAL 0)
            file(REMOVE "${_fsr4_file}")
            message(FATAL_ERROR "Could not download ${_fsr4_name} (${_fsr4_status})")
        endif()
        file(SHA256 "${_fsr4_file}" _fsr4_actual)
        if(NOT _fsr4_actual STREQUAL _fsr4_sha256)
            file(REMOVE "${_fsr4_file}")
            message(FATAL_ERROR "${_fsr4_name} is not the pinned file (SHA-256 ${_fsr4_actual})")
        endif()
    endif()
    list(APPEND CS_FSR4_RUNTIME_DLLS "${_fsr4_file}")
endforeach()
