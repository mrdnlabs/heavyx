ARG ARCH=aarch64
# The oldest SDK that can build a signable (schema v2) package. A newer one
# raises the AXIS OS version cameras need: 12.11.1 refuses 12.11.118.
ARG VERSION=12.10.0
ARG UBUNTU_VERSION=24.04
ARG REPO=docker.io/axisecp
ARG SDK=acap-native-sdk

#-------------------------------------------------------------------------------
# Stage 1: TensorFlow environment (cached layer)
#-------------------------------------------------------------------------------
FROM ${REPO}/${SDK}:${VERSION}-${ARCH}-ubuntu${UBUNTU_VERSION} AS tensorflow-base

RUN apt-get update && apt-get install -y --no-install-recommends \
    python3 \
    python3-pip \
    python3-venv \
    && rm -rf /var/lib/apt/lists/*

# Create a virtual environment for installations using pip
RUN python3 -m venv /opt/venv

# Install TensorFlow for model parameter extraction (CACHED). Pinned: numpy 2.6.0
# breaks "import tensorflow" in 2.22.1.
RUN . /opt/venv/bin/activate && pip install --no-cache-dir tensorflow==2.22.1 numpy==2.5.5

#-------------------------------------------------------------------------------
# Stage 2: Build ACAP application
#-------------------------------------------------------------------------------
FROM tensorflow-base

WORKDIR /opt/app

# Copy application source, headers, and prebuilt libraries
COPY ./app .

# Ensure local lib and include directories exist (if not already present)
RUN mkdir -p lib include

# Extract model parameters using TensorFlow (generates model_params.h)
RUN . /opt/venv/bin/activate && python extract_model_params.py 'model/model.tflite'

# Axis only signs packages whose manifest carries the signer's own vendor name
# (the e-mail of their Axis account) and vendor ID. Those stay out of the
# repository and are filled in here; build.sh reads them from signing.env.
# Without them the package builds normally, but cannot be signed.
ARG VENDOR=
ARG VENDOR_ID=
RUN if [ -n "$VENDOR" ] && [ -n "$VENDOR_ID" ]; then \
        VENDOR="$VENDOR" VENDOR_ID="$VENDOR_ID" python3 -c "import json, os; p = 'manifest.json'; m = json.load(open(p)); m['acapPackageConf']['setup'].update(vendor=os.environ['VENDOR'], vendorId=os.environ['VENDOR_ID']); json.dump(m, open(p, 'w'), indent=4)"; \
    fi

# Build and package ACAP application with assets required by your app
ARG CHIP=
RUN . /opt/axis/acapsdk/environment-setup* && acap-build . \
    -a 'settings/settings.json' \
    -a 'settings/events.json' \
    -a 'settings/mqtt.json' \
    -a 'model/model.tflite' \
    -a 'model/labels.txt'
