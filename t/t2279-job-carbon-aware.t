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

test_expect_success 'job-list reports consent and its numeric bound' '
    carbon_id=$(flux submit --urgency=hold --carbon-aware \
        --carbon-max-delay=6h \
        --setattr=power.aware=true --setattr=power.min-percent=50 true) &&
    flux jobs --json $carbon_id >carbon-job.json &&
    jq -e ".carbon_aware == true and .carbon_max_delay == 21600 and \
        ((has(\"power_aware\") | not) or \
         (.power_aware == true and .power_min_percent == 50))" \
        carbon-job.json &&
    flux jobs -no "{carbon_aware} {carbon_max_delay:.1f}" $carbon_id \
        >carbon-fields.out &&
    echo "True 21600.0" >carbon-fields.expected &&
    test_cmp carbon-fields.expected carbon-fields.out
'

test_expect_success 'absent bounds and zero remain distinguishable' '
    ordinary_id=$(flux submit --urgency=hold true) &&
    zero_id=$(flux submit --urgency=hold --carbon-aware \
        --carbon-max-delay=0 true) &&
    disabled_id=$(flux submit --urgency=hold --setattr=carbon.aware=false true) &&
    flux jobs --json $ordinary_id \
        | jq -e ".carbon_aware == false and (has(\"carbon_max_delay\") | not)" &&
    flux jobs --json $zero_id \
        | jq -e ".carbon_aware == true and .carbon_max_delay == 0" &&
    flux jobs --json $disabled_id \
        | jq -e ".carbon_aware == false and (has(\"carbon_max_delay\") | not)"
'

test_expect_success 'job-list reload reconstructs the declaration' '
    flux module reload job-list &&
    flux jobs --json $carbon_id \
        | jq -e ".carbon_aware == true and .carbon_max_delay == 21600 and \
            ((has(\"power_aware\") | not) or \
             (.power_aware == true and .power_min_percent == 50))" &&
    flux cancel $carbon_id $ordinary_id $zero_id $disabled_id
'

# The power declaration is an unknown system attribute in a carbon-only build.
test_expect_success 'malformed carbon metadata preserves counts and other consent' '
    flux submit --dry-run -n2 true >listing-base.json &&
    for declaration in 42 "{\"aware\":true,\"max-delay\":\"invalid\"}" \
        "{\"aware\":true}" "{\"aware\":true,\"max-delay\":-1}"; do
        jq --argjson carbon "$declaration" \
            ".attributes.system.carbon = \$carbon |
             .attributes.system.power = {aware:true}" listing-base.json \
            >malformed-carbon.json &&
        id=$(flux job submit --urgency=0 --flags=novalidate \
            malformed-carbon.json) &&
        for phase in initial reload; do
            if test "$phase" = reload; then
                flux module reload job-list || return 1
            fi &&
            flux jobs --json $id >malformed-job.json &&
            jq -e ".ntasks == 2 and .ncores == 2 and \
                .carbon_aware == false and \
                (has(\"carbon_max_delay\") | not) and \
                ((has(\"power_aware\") | not) or \
                 (.power_aware == true and (has(\"power_min_percent\") | not)))" \
                malformed-job.json \
                || return 1
        done &&
        flux cancel $id || return 1
    done
'

test_done
