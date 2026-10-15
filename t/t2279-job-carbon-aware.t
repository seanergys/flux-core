#!/bin/sh

test_description='Test bounded carbon-aware job declarations'

. $(dirname $0)/sharness.sh

test_under_flux 2 job -Slog-stderr-level=1

JOBSPEC=${SHARNESS_TEST_SRCDIR}/jobspec
Y2J="flux python ${JOBSPEC}/y2j.py"

# Check each invalid declaration separately: a bulk submission exit status
# would conceal an accepted invalid jobspec among other rejected jobspecs.
for spec in ${JOBSPEC}/invalid/carbon_*.yaml; do
    name=$(basename "$spec")
    test_expect_success "ingest rejects $name" "
        $Y2J <$spec >invalid.json &&
        test_must_fail flux job submit invalid.json 2>invalid.err &&
        grep attributes.system.carbon invalid.err
    "
done

test_expect_success 'bounded carbon declaration is accepted' '
    flux submit --wait \
        --setattr=carbon.aware=true --setattr=carbon.max-delay=21600 true
'

test_expect_success 'zero carbon delay is accepted' '
    flux submit --wait \
        --setattr=carbon.aware=true --setattr=carbon.max-delay=0 true
'

test_expect_success 'empty and disabled declarations do not opt in' '
    flux submit --wait --setattr=carbon={} true &&
    flux submit --wait --setattr=carbon.aware=false true
'

test_expect_success 'ingest rejects non-finite JSON numbers' '
    flux submit --dry-run true >base.json &&
    for value in NaN Infinity -Infinity; do
        jq ".attributes.system.carbon = {aware:true,\"max-delay\":0}" \
            base.json | sed "s/\"max-delay\": 0/\"max-delay\": $value/" \
            >nonfinite.json &&
        test_must_fail flux job submit nonfinite.json || return 1
    done
'

test_expect_success 'submission commands accept bounded carbon consent' '
    for cmd in submit run alloc; do
        flux $cmd -n1 --dry-run --carbon-aware --carbon-max-delay=6h true \
            >$cmd.json &&
        jq -e ".attributes.system.carbon == {aware:true,\"max-delay\":21600}" \
            $cmd.json || return 1
    done &&
    flux batch -n1 --dry-run --carbon-aware --carbon-max-delay=6h --wrap true \
        >batch.json &&
    jq -e ".attributes.system.carbon == {aware:true,\"max-delay\":21600}" batch.json
'

test_expect_success 'CLI numeric delay is seconds and zero is accepted' '
    flux submit --dry-run --carbon-aware --carbon-max-delay=120 true \
        | jq -e ".attributes.system.carbon[\"max-delay\"] == 120" &&
    flux submit --dry-run --carbon-aware --carbon-max-delay=0 true \
        | jq -e ".attributes.system.carbon[\"max-delay\"] == 0"
'

test_expect_success 'CLI and setattr create equivalent declarations' '
    flux submit --dry-run --carbon-aware --carbon-max-delay=6h true \
        | jq -S .attributes.system.carbon >options.json &&
    flux submit --dry-run --setattr=carbon.aware=true \
        --setattr=carbon.max-delay=21600 true \
        | jq -S .attributes.system.carbon >attributes.json &&
    flux submit --dry-run --carbon-aware --setattr=carbon.max-delay=21600 true \
        | jq -S .attributes.system.carbon >mixed.json &&
    jq -s -e "length == 3 and .[0] == .[1] and .[0] == .[2]" \
        options.json attributes.json mixed.json
'

test_expect_success 'CLI requires consent and a finite bound' '
    test_must_fail flux submit --dry-run --carbon-aware true &&
    test_must_fail flux submit --dry-run --carbon-max-delay=6h true &&
    for delay in -1 inf nan invalid; do
        test_must_fail flux submit --dry-run \
            --carbon-aware --carbon-max-delay=$delay true || return 1
    done
'

test_expect_success 'absent options and explicit attributes retain consent' '
    flux submit --dry-run true \
        | jq -e ".attributes.system | has(\"carbon\") | not" &&
    flux submit --dry-run --carbon-aware --carbon-max-delay=6h \
        --setattr=carbon.max-delay=60 true \
        | jq -e ".attributes.system.carbon[\"max-delay\"] == 60"
'

test_expect_success 'bulk submission expands carbon delay templates' '
    flux bulksubmit --wait --carbon-aware --carbon-max-delay={} \
        true ::: 1h 2h >bulk.ids &&
    : >bulk.json &&
    for job in $(cat bulk.ids); do
        flux job info $job jobspec >>bulk.json || return 1
    done &&
    jq -s -e "map(.attributes.system.carbon[\"max-delay\"]) | sort == [3600,7200]" \
        bulk.json
'

test_expect_success 'bulk submission retains consent with a constant delay' '
    flux bulksubmit --wait --carbon-aware --carbon-max-delay=1h \
        true ::: first second >bulk-constant.ids &&
    for job in $(cat bulk-constant.ids); do
        flux job info $job jobspec \
            | jq -e ".attributes.system.carbon == {aware:true,\"max-delay\":3600}" \
            || return 1
    done
'

test_expect_success 'bulk submission without options leaves no declaration' '
    flux bulksubmit --wait true ::: first second >bulk-ordinary.ids &&
    for job in $(cat bulk-ordinary.ids); do
        flux job info $job jobspec \
            | jq -e ".attributes.system | has(\"carbon\") | not" || return 1
    done
'

test_done
